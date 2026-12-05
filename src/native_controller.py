"""Render original V4.10 CPUs and HSP in one local arm64 process."""

import argparse
import ctypes as ct
from hashlib import sha256
import json
import os
from pathlib import Path
from time import perf_counter, sleep, thread_time_ns
from weakref import finalize

from .experimental_prom import build_proms, write_provenance
from .experimental_render import pcm24, write_wave
from .hsp import SAMPLE_MASK
from .large_hall import describe_decay
from .live_engine import SAMPLE_RATE, load_wave, summarize_latency
from .native_hsp import MAX_FRAMES, NativeProms, ROWS, USAGE
from .prom_analysis import ROOT, diagnostic_programs


LIBRARY = ROOT / "analysis/local/native-controller-v410/liblex480_controller.dylib"
MAX_EDITS = 16
EVENTS = ("wcs", "strobe", "unused", "im1", "reti", "peak_read", "peak_dma", "duart_irq", "host_ram",
          "parameter_start", "parameter_done", "page_select", "dab_capture", "dab_read")
Z80_REGISTERS = "AF BC DE HL AF_ BC_ DE_ HL_ IX IY SP I R".split()
HOST_REGISTERS = "D0 D1 D2 D3 D4 D5 D6 D7 A0 A1 A2 A3 A4 A5 A6 SP TF SVF IPL XF NF ZF VF CF".split()


class Edit(ct.Structure):
    _fields_ = [(name, ct.c_uint32) for name in ("offset", "parameter", "value")]


class Event(ct.Structure):
    _fields_ = [("tick", ct.c_uint64), ("slave", ct.c_int32),
                *((name, ct.c_uint32) for name in ("kind", "pc", "address", "value", "size"))]


class Metrics(ct.Structure):
    _fields_ = [(name, ct.c_uint64) for name in ("host_ns", "z80_ns", "hsp_ns", "host_instructions")]
    _fields_.append(("automation", ct.c_bool))
    _fields_.append(("host_cpu_ns", ct.c_uint64))
    _fields_.append(("host_specialized_instructions", ct.c_uint64))
    _fields_.append(("z80_instructions", ct.c_uint64))
    _fields_.append(("z80_specialized_instructions", ct.c_uint64))


class CpuState(ct.Structure):
    _fields_ = [
        *((name, ct.c_uint64) for name in ("tick", "instructions", "interruptible_at", "irq_count")),
        ("pc", ct.c_uint32), ("register_count", ct.c_uint32), ("irq_return", ct.c_int32),
        ("irq_pending", ct.c_bool), ("registers", ct.c_uint32 * 32),
        ("ram", ct.c_void_p), ("ram_size", ct.c_uint32),
    ]

    def ram_digest(self):
        return sha256(ct.string_at(self.ram, self.ram_size)).hexdigest()


def load_library(path):
    lib = ct.CDLL(str(path))
    for name, result, arguments in (
        ("create", ct.c_void_p, (ct.c_char_p, ROWS, ROWS, ct.c_char_p, ct.c_size_t)),
        ("destroy", None, (ct.c_void_p,)),
        ("render", ct.c_int, (ct.c_void_p, ct.POINTER(ct.c_uint32), ct.POINTER(ct.c_int32),
                             ct.c_uint, ct.POINTER(Edit), ct.c_uint, ct.POINTER(Metrics))),
        ("events", ct.POINTER(Event), (ct.c_void_p, ct.POINTER(ct.c_uint))),
        ("state", None, (ct.c_void_p, ct.c_int, ct.POINTER(CpuState))),
        ("prom_usage", None, (ct.c_void_p, ROWS, USAGE)),
        ("wcs_writes", ct.c_uint64, (ct.c_void_p, ct.c_uint)),
        ("error", ct.c_char_p, (ct.c_void_p,)),
    ):
        function = getattr(lib, "lex480_controller_" + name)
        function.restype, function.argtypes = result, arguments
    return lib


class NativeController:
    def __init__(self, path, tables, *, library=LIBRARY):
        self.lib = load_library(library)
        self.proms = NativeProms(tables)
        error = ct.create_string_buffer(256)
        self.board = self.lib.lex480_controller_create(os.fsencode(path), *self.proms.images(), error, len(error))
        if not self.board:
            raise RuntimeError(error.value.decode())
        finalize(self, self.lib.lex480_controller_destroy, self.board)
        self.input = (ct.c_uint32 * (2 * MAX_FRAMES))()
        self.output = (ct.c_int32 * (2 * MAX_FRAMES))()
        self.edits = (Edit * MAX_EDITS)()
        self.metrics = Metrics()
        self.cpu_seconds = 0.0

    def process(self, samples, edits=(), *, profile=False):
        if not 1 <= len(samples) <= MAX_FRAMES or len(edits) > MAX_EDITS:
            raise ValueError(f"Native block accepts up to {MAX_FRAMES} frames and {MAX_EDITS} edits")
        for i, (left, right) in enumerate(samples):
            if not (-0x20000 <= left < 0x20000 and -0x20000 <= right < 0x20000):
                raise ValueError("Native input requires signed 18-bit PCM")
            self.input[2 * i] = left & SAMPLE_MASK
            self.input[2 * i + 1] = right & SAMPLE_MASK
        for i, (offset, parameter, value) in enumerate(edits):
            if not 0 <= offset < len(samples) or not 0 <= parameter <= 0xffff or not 0 <= value <= 0xffff:
                raise ValueError("Invalid native edit")
            self.edits[i] = Edit(offset, parameter, value)
        cpu_start = thread_time_ns() if profile else 0
        started = perf_counter()
        count = self.lib.lex480_controller_render(self.board, self.input, self.output, len(samples),
                                                  self.edits, len(edits), ct.byref(self.metrics) if profile else None)
        elapsed = perf_counter() - started
        if profile:
            self.cpu_seconds = (thread_time_ns() - cpu_start) / 1e9
        if count < 0:
            raise RuntimeError(self.lib.lex480_controller_error(self.board).decode())
        return list(zip(self.output[:2 * count:2], self.output[1:2 * count:2])), elapsed

    def trace(self):
        count = ct.c_uint()
        events = self.lib.lex480_controller_events(self.board, ct.byref(count))
        return ct.string_at(events, count.value * ct.sizeof(Event))

    def snapshot(self, cpu):
        state = CpuState()
        self.lib.lex480_controller_state(self.board, cpu, ct.byref(state))
        return state

    def save_state(self, output):
        with (output / "live-cpu-state.tsv").open("w") as file:
            file.write("cpu\tzclk\tinstructions\tpc\tirq_eligible_after\tirq_pending\tirq_return\tram_sha256\t"
                       + "\t".join(Z80_REGISTERS) + "\n")
            for cpu in (0, 1):
                state = self.snapshot(cpu)
                if state.register_count != len(Z80_REGISTERS):
                    raise ValueError("Prepared Z80 register layout differs")
                file.write(f"{cpu}\t{state.tick}\t{state.instructions}\t{state.pc:04x}\t{state.interruptible_at}"
                           f"\t{str(state.irq_pending).lower()}\t{state.irq_return}\t{state.ram_digest()}\t"
                           + "\t".join(f"{r:04x}" for r in state.registers[:state.register_count]) + "\n")
        with (output / "live-host-state.tsv").open("w") as file:
            file.write("zclk\tinstructions\tpc\tirq_count\tram_sha256\t" + "\t".join(HOST_REGISTERS) + "\n")
            state = self.snapshot(-1)
            if state.register_count != len(HOST_REGISTERS):
                raise ValueError("Prepared 68008 register layout differs")
            file.write(f"{state.tick}\t{state.instructions}\t{state.pc:06x}\t{state.irq_count}\t{state.ram_digest()}\t"
                       + "\t".join(f"{r:08x}" for r in state.registers[:state.register_count]) + "\n")

    @property
    def used(self):
        return self.proms.provenance(lambda rows, used: self.lib.lex480_controller_prom_usage(self.board, rows, used))


def latency_report(timings, block_size, warmup=8):
    full = [row for row in timings if row["frames"] == block_size]
    warmed = full[warmup:]
    budget = block_size / SAMPLE_RATE
    return {
        "budget_ms": budget * 1000, "warmup_blocks": warmup,
        "all": summarize_latency([row["seconds"] for row in full], budget),
        "after_warmup": summarize_latency([row["seconds"] for row in warmed], budget),
        "automation": summarize_latency([row["seconds"] for row in warmed if row["automation"]], budget),
    }


def save_trace(path, packets):
    with path.open("w") as file:
        file.write("zclk,slave,kind,pc,address,bytes\n")
        for packet in packets:
            for row in (Event * (len(packet) // ct.sizeof(Event))).from_buffer_copy(packet):
                file.write(f"{row.tick},{row.slave},{EVENTS[row.kind]},{row.pc:04x},{row.address:04x},"
                           f"{row.value:0{row.size * 2}x}\n")


def render(prepared, inputs, output, *, edits=(), block_size=128, profile=True, paced=False, library=LIBRARY,
           host_counts=False, wide_multiply=False):
    if not inputs or not 1 <= block_size <= MAX_FRAMES:
        raise ValueError("Need a nonempty stream and block size 1..512")
    edits = sorted(edits, key=lambda edit: edit[0])
    if any(not 0 <= frame < len(inputs) for frame, _, _ in edits):
        raise ValueError("Parameter edit must be inside the audio stream")
    preparation = json.loads(prepared.read_text())
    output.mkdir(parents=True, exist_ok=True)
    began = perf_counter()
    tables = build_proms(diagnostic_programs(ROOT / "roms" / "480L-v410.zip"), wide_multiply=wide_multiply)
    engine = NativeController(preparation["prepared"], tables, library=library)
    if host_counts:
        counts = (ct.c_uint32 * 0x100000)()
        counter = engine.lib.lex480_controller_count_host
        counter.argtypes = ct.c_void_p, ct.POINTER(ct.c_uint32), ct.c_uint
        counter.restype = None
        counter(engine.board, counts, len(counts))
        z80_counts = [(ct.c_uint32 * 0x10000)() for _ in range(2)]
        if hasattr(engine.lib, "lex480_controller_count_z80"):
            z80_counter = engine.lib.lex480_controller_count_z80
            z80_counter.argtypes = ct.c_void_p, ct.c_uint, ct.POINTER(ct.c_uint32), ct.c_uint
            z80_counter.restype = None
            for slave, values in enumerate(z80_counts):
                z80_counter(engine.board, slave, values, len(values))
    startup = perf_counter() - began
    samples, timings, trace = [], [], []
    load_before = os.getloadavg()
    edit_index = 0
    render_seconds = 0.0
    deadline_origin = perf_counter()
    for start in range(0, len(inputs), block_size):
        block = inputs[start:start + block_size]
        block_edits = []
        while edit_index < len(edits) and edits[edit_index][0] < start + len(block):
            frame, index, value = edits[edit_index]
            block_edits.append((frame - start, index, value))
            edit_index += 1
        if paced:
            delay = deadline_origin + start / SAMPLE_RATE - perf_counter()
            if delay > 0:
                sleep(delay)
        try:
            result, elapsed = engine.process(block, block_edits, profile=profile)
        except RuntimeError as error:
            save_trace(output / "partial-live-bus.csv", [*trace, engine.trace()])
            raise RuntimeError(f"Block at frame {start}: {error}") from error
        render_seconds += elapsed
        if profile:
            metrics = engine.metrics
            timings.append({"frame": start, "frames": len(block), "seconds": elapsed,
                            "cpu_seconds": engine.cpu_seconds, "automation": metrics.automation,
                            "host_instructions": metrics.host_instructions, "host_seconds": metrics.host_ns / 1e9,
                            "host_cpu_seconds": metrics.host_cpu_ns / 1e9,
                            "host_specialized_instructions": metrics.host_specialized_instructions,
                            "z80_instructions": metrics.z80_instructions,
                            "z80_specialized_instructions": metrics.z80_specialized_instructions,
                            "z80_seconds": metrics.z80_ns / 1e9, "hsp_seconds": metrics.hsp_ns / 1e9})
            if paced:
                timings[-1]["scheduled_seconds"] = perf_counter() - (deadline_origin + start / SAMPLE_RATE)
        trace.append(engine.trace())
        samples.extend(result)
    final, flush = engine.process(((0, 0),))
    trace.append(engine.trace())
    samples.extend(final)
    if len(samples) != len(inputs):
        raise RuntimeError("One-frame WCS fetch pipeline lost PCM")
    save_trace(output / "live-bus.csv", trace)
    payload = pcm24(samples)
    write_wave(output / "output.wav", payload)
    write_provenance(output / "prom-provenance.csv", tables, engine.used)
    engine.save_state(output)
    if host_counts:
        (output / "host-counts.json").write_text(json.dumps({pc: n for pc, n in enumerate(counts) if n}) + "\n")
        for slave, values in enumerate(z80_counts):
            output_counts = {pc: n for pc, n in enumerate(values) if n}
            if output_counts:
                (output / f"z80-{slave}-counts.json").write_text(json.dumps(output_counts) + "\n")
    report = {
        **({"experimental_wide_multiply": True} if wide_multiply else {}),
        "preset": preparation["preset"], "experimental": True, "sample_rate": SAMPLE_RATE, "frames": len(inputs),
        "cpu_backend": "native-pcode", "hsp_backend": "native", "block_size": block_size,
        "paced": paced, "system_load_average_before": load_before, "system_load_average_after": os.getloadavg(),
        "firmware_capture": str(output.resolve()), "prepared": preparation["prepared"],
        "preparation_s": preparation["prepare_s"], "startup_s": startup,
        "parameter_edits": edits, "render_s": render_seconds, "flush_s": flush,
        "realtime_multiple": len(inputs) / SAMPLE_RATE / render_seconds,
        "active_wcs_writes": [engine.lib.lex480_controller_wcs_writes(engine.board, i) for i in (0, 1)],
        "input_pcm_sha256": sha256(pcm24(inputs)).hexdigest(), "pcm_sha256": sha256(payload).hexdigest(),
        "binary_sha256": sha256(library.read_bytes()).hexdigest(), "channels": describe_decay(samples),
    }
    if profile:
        report["block_latency"] = latency_report(timings, block_size)
        if paced:
            budget = block_size / SAMPLE_RATE
            report["paced_schedule"] = summarize_latency(
                [row["scheduled_seconds"] for row in timings if row["frames"] == block_size][8:], budget)
        (output / "block-times.json").write_text(json.dumps(timings, indent=2) + "\n")
    (output / "report.json").write_text(json.dumps(report, indent=2) + "\n")
    return report


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("prepared", type=Path)
    parser.add_argument("input", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--block-size", type=int, default=128)
    parser.add_argument("--edit", nargs=3, action="append", type=lambda arg: int(arg, 0), default=[])
    parser.add_argument("--no-profile", action="store_true")
    parser.add_argument("--paced", action="store_true")
    parser.add_argument("--host-counts", action="store_true")
    parser.add_argument("--wide-multiply", action="store_true", help="Enable the experimental 12-bit ARU profile")
    parser.add_argument("--library", type=Path, default=LIBRARY)
    args = parser.parse_args(argv)
    try:
        report = render(args.prepared, load_wave(args.input), args.output, edits=args.edit,
                        block_size=args.block_size, profile=not args.no_profile, paced=args.paced,
                        library=args.library, host_counts=args.host_counts, wide_multiply=args.wide_multiply)
    except (ValueError, RuntimeError, OSError) as error:
        parser.exit(2, f"Native controller blocked: {error}\n")
    print(f"{report['pcm_sha256']}  {report['realtime_multiple']:.3f}x real time")


if __name__ == "__main__":
    main()
