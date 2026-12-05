"""Run V4.10 CPUs and the experimental HSP together on a local 48 kHz stream."""

import argparse
from collections import defaultdict
from hashlib import sha256
import json
from math import ceil
import os
from pathlib import Path
import signal
from struct import Struct
import subprocess
from time import perf_counter
import wave

from .experimental_prom import build_proms, write_provenance
from .experimental_render import pcm24, write_wave
from .hsp import SAMPLE_MASK
from .large_hall import describe_decay
from .native_hsp import NativeHspStream
from .prom_analysis import ROOT, diagnostic_programs
from .wcs_replay import HspStream, wcs_location, write_frame

SAMPLE_RATE = 48_000
PACK_CODE = Struct(">II")


class FirmwareError(RuntimeError):
    pass


class FirmwareSession:
    """Local process protocol. Write events are generated while processing this input."""

    def __init__(self, preset, log, *, bounded_startup=False):
        self.log = log
        self.directory = None
        self.writes = []
        self.timing = None
        self.frames = 0
        self.process = subprocess.Popen(
            [str(ROOT / "tools" / "run_preset.sh"), "--preset", preset,
             "--live-bounded" if bounded_startup else "--live", "1"],
            cwd=ROOT, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
            text=True, start_new_session=True,
        )

    def read(self, expected):
        for line in self.process.stdout:
            echo = line.rstrip("\n")
            if not echo.startswith("L480 "):
                self.log.write(line)
                self.log.flush()
                continue
            _, kind, *args = echo.split(" ")
            if kind == "DIR":
                self.directory = Path(" ".join(args))
            elif kind == "W":
                tick, slave, _, pc, address, data = args[0].split(",")
                self.writes.append((int(tick), int(slave), int(pc, 16), int(address, 16), int(data, 16)))
            elif kind == "TIME":
                self.timing = tuple(map(int, args))
            elif kind == "ERROR":
                raise FirmwareError(" ".join(args))
            elif kind == expected:
                return args
            else:
                raise FirmwareError(f"Expected {expected}, received {kind}")
        raise FirmwareError(f"Firmware exited before {expected}. Log is {self.log.name}")

    def command(self, line, expected="END"):
        self.process.stdin.write(line + "\n")
        self.process.stdin.flush()
        return self.read(expected)

    def __enter__(self):
        try:
            page0, left, page1, right = self.read("READY")
            self.initial = (bytes.fromhex(left), bytes.fromhex(right))
            self.active = (int(page0), int(page1))
            return self
        except BaseException:
            self.stop()
            raise

    def __exit__(self, kind, value, traceback):
        try:
            if kind is None:
                self.command("Q", "BYE")
                self.process.stdin.close()
                for line in self.process.stdout:
                    self.log.write(line)
                if self.process.wait(timeout=15) != 0:
                    raise FirmwareError(f"Firmware shutdown failed. Log is {self.log.name}")
        finally:
            self.stop()

    def stop(self):
        if self.process.poll() is None:
            os.killpg(self.process.pid, signal.SIGTERM)
            self.process.wait(timeout=15)
        try:
            self.process.stdin.close()
        except BrokenPipeError:
            pass
        self.process.stdout.close()


class LiveEngine:
    """A stereo stream with one frame of lookahead for the HSP fetch pipeline."""

    def __init__(self, firmware, tables, *, hsp=HspStream):
        self.firmware = firmware
        self.raw = tuple(map(bytearray, firmware.initial))
        self.page_data = hsp.page_data
        self.pages = tuple(map(self.page_data, self.raw))
        self.hsp = hsp(self.pages, tables, extend=True)
        self.pending = defaultdict(dict)
        self.previous = None
        self.write_counts = [0, 0]
        self.frame_index = 0
        self.firmware_seconds = 0.0
        self.hsp_seconds = 0.0
        self.processing = {}

    def edit(self, parameter, value):
        self.firmware.command(f"P {parameter} {value}")

    def process(self, samples):
        started = perf_counter()
        samples = tuple(samples)
        if not 1 <= len(samples) <= 512:
            raise ValueError("A block requires 1..512 stereo samples")
        if any(len(pair) != 2 or any(not -0x20000 <= code < 0x20000 for code in pair) for pair in samples):
            raise ValueError("Input expects two signed 18-bit PCM codes per frame")
        codes = tuple((left & SAMPLE_MASK, right & SAMPLE_MASK) for left, right in samples)
        packed = b"".join(PACK_CODE.pack(left, right) for left, right in codes)
        sent = perf_counter()
        end, = self.firmware.command("B " + packed.hex())
        responded = perf_counter()
        self.firmware_seconds += responded - sent
        if int(end) != self.frame_index + len(samples):
            raise FirmwareError("CPU and HSP stream frame counts diverged")
        self.schedule_writes()
        start = perf_counter()
        windows = []
        for inputs in codes:
            changes = self.pending.pop(self.frame_index, {})
            if any(self.raw[slave][index] != value for (slave, index), value in changes.items()):
                for (slave, index), value in changes.items():
                    self.raw[slave][index] = value
                self.pages = tuple(map(self.page_data, self.raw))
            if self.previous is not None:
                previous_pages, previous_inputs = self.previous
                if not windows or windows[-1][0] is not previous_pages or windows[-1][1] is not self.pages:
                    windows.append((previous_pages, self.pages, []))
                windows[-1][2].append(previous_inputs)
            self.previous = self.pages, inputs
            self.frame_index += 1
        result = []
        for current, following, frames in windows:
            result.extend(self.hsp.frames(current, following, frames))
        hsp_seconds = perf_counter() - start
        self.hsp_seconds += hsp_seconds
        self.processing = {"pack_seconds": sent - started, "pipe_seconds": responded - sent,
                           "wcs_schedule_seconds": start - responded, "hsp_seconds": hsp_seconds}
        return result

    def schedule_writes(self):
        for tick, slave, pc, address, value in self.firmware.writes:
            page, index = wcs_location(address)
            if page != self.firmware.active[slave]:
                continue
            target = write_frame(tick, index)
            if target < self.frame_index:
                raise FirmwareError(f"Z80 PC {pc:04x} wrote WCS after the modeled fetch in frame {target}")
            self.pending[target][slave, index] = value
            self.write_counts[slave] += 1
        self.firmware.writes.clear()

    def finish(self):
        if self.previous is None:
            return []
        output = self.process(((0, 0),))
        self.previous = None
        return output


def load_wave(path):
    with wave.open(str(path), "rb") as wav:
        if wav.getframerate() != SAMPLE_RATE or wav.getnchannels() != 2 or wav.getsampwidth() not in (2, 3, 4):
            raise ValueError("Input requires 16/24/32-bit PCM stereo WAV at 48 kHz")
        size = wav.getsampwidth()
        payload = wav.readframes(wav.getnframes())
    shift = size * 8 - 18
    codes = [int.from_bytes(payload[i:i + size], "little", signed=True) for i in range(0, len(payload), size)]
    if shift >= 0:
        codes = [code >> shift for code in codes]
    else:
        codes = [code << -shift for code in codes]
    return tuple(zip(codes[::2], codes[1::2]))


def summarize_latency(values, budget):
    if not values:
        return None
    ordered = sorted(values)
    return {"blocks": len(values), "p50_ms": ordered[ceil(len(values) * 0.50) - 1] * 1000,
            "p95_ms": ordered[ceil(len(values) * 0.95) - 1] * 1000,
            "p99_ms": ordered[ceil(len(values) * 0.99) - 1] * 1000,
            "max_ms": ordered[-1] * 1000, "over_budget": sum(value > budget for value in values)}


def render(preset, inputs, output, *, edits=(), block_size=128, profile=False, hsp="python", cpu="ghidra",
           bounded_startup=False):
    if not inputs or not 1 <= block_size <= 512:
        raise ValueError("Need a nonempty stream and block size 1..512")
    edits = tuple(edits)
    if any(not 0 <= frame < len(inputs) for frame, _, _ in edits):
        raise ValueError("Parameter edit must be inside the audio stream")
    boundaries = defaultdict(list)
    for frame, index, value in edits:
        boundaries[frame].append((index, value))
    stops = sorted({0, len(inputs), *range(0, len(inputs), block_size), *boundaries})
    output.mkdir(parents=True, exist_ok=True)
    startup = perf_counter()
    samples = []
    timings = []
    with (output / "ghidra-console.log").open("w") as log, FirmwareSession(
            preset, log, bounded_startup=bounded_startup) as firmware:
        startup_seconds = perf_counter() - startup
        diagnostics = diagnostic_programs(ROOT / "roms" / "480L-v410.zip")
        tables = build_proms(diagnostics)
        if cpu != "ghidra":
            firmware.command("C " + {"cached-z80": "z80", "cached": "all"}[cpu])
        engine = LiveEngine(firmware, tables, hsp={"python": HspStream, "native": NativeHspStream}[hsp])
        if profile:
            firmware.command("T")
        began = perf_counter()
        edit_pending = False
        for start, stop in zip(stops, stops[1:]):
            block_start = perf_counter()
            java_edit = [0] * 7
            automation = edit_pending or bool(boundaries[start])
            for index, value in boundaries[start]:
                engine.edit(index, value)
                if profile:
                    java_edit = [a + b for a, b in zip(java_edit, firmware.timing)]
            audio_start = perf_counter()
            samples.extend(engine.process(inputs[start:stop]))
            if profile:
                complete = perf_counter()
                java, z80, host, edit_pending, host_steps, decode_ns, decodes = firmware.timing
                timings.append({
                    "frame": start, "frames": stop - start, "automation": automation,
                    "seconds": complete - block_start, "edit_seconds": audio_start - block_start,
                    **engine.processing, "java_seconds": java / 1e9, "z80_seconds": z80 / 1e9,
                    "host_seconds": host / 1e9, "java_edit_seconds": java_edit[0] / 1e9,
                    "host_edit_seconds": java_edit[2] / 1e9,
                    "host_instructions": host_steps + java_edit[4], "host_decodes": decodes + java_edit[6],
                    "host_decode_seconds": (decode_ns + java_edit[5]) / 1e9,
                })
        samples.extend(engine.finish())
        elapsed = perf_counter() - began
    if len(samples) != len(inputs):
        raise FirmwareError("Output did not preserve the number of input frames")
    started_io = perf_counter()
    payload = pcm24(samples)
    write_wave(output / "output.wav", payload)
    output_seconds = perf_counter() - started_io
    write_provenance(output / "prom-provenance.csv", tables, engine.hsp.used)
    report = {"preset": preset, "experimental": True, "sample_rate": SAMPLE_RATE, "frames": len(samples),
              "hsp_backend": hsp, "cpu_backend": cpu,
              "firmware_capture": str(firmware.directory), "parameter_edits": list(edits),
              "block_size": block_size, "startup_s": startup_seconds, "bounded_startup": bounded_startup, "render_s": elapsed,
              "pcm_pack_and_wave_write_s": output_seconds,
              "firmware_s": engine.firmware_seconds, "hsp_s": engine.hsp_seconds,
              "realtime_multiple": len(samples) / SAMPLE_RATE / elapsed, "active_wcs_writes": engine.write_counts,
              "input_pcm_sha256": sha256(pcm24(inputs)).hexdigest(), "pcm_sha256": sha256(payload).hexdigest(),
              "channels": describe_decay(samples)}
    if hsp == "native":
        report["hsp_plan_s"] = engine.hsp.plan_seconds
        report["hsp_native_s"] = engine.hsp.native_seconds
    if profile:
        warmup = 8
        full = [row for row in timings if row["frames"] == block_size]
        measured = full[warmup:]
        budget = block_size / SAMPLE_RATE
        report["block_latency"] = {
            "budget_ms": budget * 1000, "warmup_blocks": warmup,
            "all": summarize_latency([row["seconds"] for row in full], budget),
            "after_warmup": summarize_latency([row["seconds"] for row in measured], budget),
            "automation": summarize_latency([row["seconds"] for row in measured if row["automation"]], budget),
            "stage_seconds": {key: sum(row[key] for row in timings) for key in timings[0]
                              if key.endswith("seconds")},
        }
        (output / "block-times.json").write_text(json.dumps(timings, indent=2) + "\n")
    (output / "report.json").write_text(json.dumps(report, indent=2) + "\n")
    return report


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("input", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--preset", default="1.1")
    parser.add_argument("--block-size", type=int, default=128)
    parser.add_argument("--profile", action="store_true")
    parser.add_argument("--hsp", choices=("python", "native"), default="python")
    parser.add_argument("--cpu", choices=("ghidra", "cached-z80", "cached"), default="ghidra")
    parser.add_argument("--bounded-startup", action="store_true")
    parser.add_argument("--edit", action="append", nargs=3, type=lambda token: int(token, 0), default=[],
                        metavar=("FRAME", "INDEX", "RAW_WORD"))
    args = parser.parse_args(argv)
    try:
        report = render(args.preset, load_wave(args.input), args.output, edits=args.edit, block_size=args.block_size,
                        profile=args.profile, hsp=args.hsp, cpu=args.cpu, bounded_startup=args.bounded_startup)
    except (ValueError, RuntimeError, OSError) as error:
        parser.exit(2, f"Live firmware engine blocked: {error}\n")
    print(f"{args.output.resolve()}  {report['realtime_multiple']:.3f}x real time")


if __name__ == "__main__":
    main()
