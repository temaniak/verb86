"""Verify live V4.10 DAB feedback, PCM and parameter edits from the factory ROM."""

import argparse
from collections import Counter
import csv
import ctypes
from hashlib import sha256
import json
from pathlib import Path

import numpy as np

from src.catalog import Rom, ROOT, load_catalog
from src.experimental_prom import build_proms
from src.experimental_render import pcm24, write_wave
from src.factory_smoke import load_diagnostics
from src.live_engine import SAMPLE_RATE, load_wave
from src.native_controller import EVENTS, Event, NativeController
from tools.verify_live_corpus import DAB_FEEDBACK_ALGORITHMS, describe_fault, end_state, read_plan, read_preparations


EDIT_FRAME = 7683
IMPULSES = (12_000, 16_800)
LOW, HIGH, RELEASE, SNARE, FRAMES = 21_600, 45_600, 72_000, 76_800, 101_760
WINDOW = 9_600
FULL_SCALE = 0x20000
BANDS = (90, 1000, 8000)
CAPTURE, READ, WCS, DONE = (EVENTS.index(name) for name in ("dab_capture", "dab_read", "wcs", "parameter_done"))


def input_signal(algorithm, snare):
    samples = np.zeros((FRAMES, 2), dtype=np.int32)
    samples[IMPULSES[0], 0] = 22000
    samples[IMPULSES[1], 1] = 18000
    frequencies = (1000,) if algorithm == 105 else BANDS
    times = np.arange(RELEASE - LOW) / SAMPLE_RATE
    tones = sum(np.sin(2 * np.pi * freq * times) for freq in frequencies) / len(frequencies)
    for channel, scale in enumerate((1.0, 0.75)):
        for start, end, dbfs in ((LOW, HIGH, -36), (HIGH, RELEASE, -9)):
            samples[start:end, channel] = np.rint(tones[start - LOW:end - LOW] * FULL_SCALE * scale * 10**(dbfs / 20))
    samples[SNARE:SNARE + len(snare)] = snare
    return samples


class BusEvidence:
    def __init__(self):
        self.hash = sha256()
        self.wcs_hash = sha256()
        self.captures = [0, 0]
        self.unknown_captures = [0, 0]
        self.reads = [0, 0]
        self.values = [set(), set()]
        self.last = [None, None]
        self.first_reads = [[], []]
        self.done = []

    def record(self, events):
        self.hash.update(events)
        for event in (Event * (len(events) // ctypes.sizeof(Event))).from_buffer_copy(events):
            slave = event.slave
            if event.kind == CAPTURE:
                if event.size:
                    assert event.size == 3 and event.value < 0x40000
                    self.captures[slave] += 1
                    self.last[slave] = (event.tick, event.value)
                else:
                    self.unknown_captures[slave] += 1
                    self.last[slave] = None
            elif event.kind == READ:
                latch = self.last[slave]
                assert latch is not None, f"Unlatched DABRD on HSP{slave} at {event.tick}"
                tick, code = latch
                assert tick < event.tick and event.value == ((code >> 2) & 255), (event.tick, slave, tick, code)
                assert 0x2000 <= event.address < 0x4000 and event.size == 1
                self.reads[slave] += 1
                self.values[slave].add(event.value)
                if len(self.first_reads[slave]) < 8:
                    self.first_reads[slave].append((event.tick, event.pc, event.address, event.value, tick, code))
            elif event.kind == WCS:
                self.wcs_hash.update(bytes(event))
            elif event.kind == DONE:
                self.done.append((event.tick, event.address, event.value))

    def summary(self):
        return {"bus_sha256": self.hash.hexdigest(), "wcs_sha256": self.wcs_hash.hexdigest(),
                "driven_captures": self.captures, "undriven_captures": self.unknown_captures,
                "reads": self.reads, "read_codes": [len(values) for values in self.values],
                "first_reads": self.first_reads, "parameter_done": self.done}


def render(prepared, library, inputs, block_size=128, edit=None):
    engine = NativeController(prepared, build_proms(load_diagnostics()), library=library)
    output = []
    bus = BusEvidence()
    frames = len(inputs)
    for start in range(0, frames, block_size):
        block = inputs[start:start + block_size]
        edits = ((EDIT_FRAME - start, *edit),) if edit and start <= EDIT_FRAME < start + len(block) else ()
        try:
            samples, _ = engine.process(block, edits)
            output.extend(samples)
            bus.record(engine.trace())
        except RuntimeError as error:
            bus.record(engine.trace())
            return None, {**bus.summary(), "failure": describe_fault(error), "committed_frames": len(output)}
    try:
        samples, _ = engine.process(((0, 0),))
    except RuntimeError as error:
        bus.record(engine.trace())
        return None, {**bus.summary(), "failure": describe_fault(error), "committed_frames": len(output)}
    bus.record(engine.trace())
    output.extend(samples)
    assert len(output) == frames
    return np.asarray(output, dtype=np.int32), {**bus.summary(), "pcm_sha256": sha256(pcm24(output)).hexdigest(),
            "cpu": [end_state(engine, cpu) for cpu in (-1, 0, 1)],
            "active_wcs_writes": [engine.lib.lex480_controller_wcs_writes(engine.board, cpu) for cpu in (0, 1)]}


def rms(values):
    return np.sqrt(np.mean(np.square(values, dtype=np.float64), axis=0))


def db(value):
    return round(float(20 * np.log10(value)), 2) if value > 0 else None


def stimulus_metrics(signal, silence):
    difference = signal - silence
    arrivals = []
    peaks = []
    for start, end in zip(IMPULSES, (*IMPULSES[1:], LOW)):
        columns = np.abs(difference[start:end])
        arrivals.append([int(indices[0]) if len(indices := np.flatnonzero(data >= 4)) else None
                         for data in columns.T])
        peaks.append([int(np.argmax(data)) if np.max(data) >= 4 else None for data in columns.T])
    return {"peak_dbfs": [db(peak / FULL_SCALE) for peak in np.max(np.abs(signal), axis=0)],
            "clipped": np.sum((signal <= -FULL_SCALE) | (signal >= FULL_SCALE - 1), axis=0).tolist(),
            "impulse_arrival_relative_frames": arrivals, "impulse_peak_relative_frames": peaks}


def steady_response(algorithm, source, output):
    if algorithm == 105:
        low = rms(output[HIGH-WINDOW:HIGH]) / rms(source[HIGH-WINDOW:HIGH])
        high = rms(output[RELEASE-WINDOW:RELEASE]) / rms(source[RELEASE-WINDOW:RELEASE])
        return {"check": "settled gains at -36 and -9 dBFS peak, L; R 25% quieter",
                "quiet_gain_db": [db(value) for value in low], "loud_gain_db": [db(value) for value in high],
                "loud_minus_quiet_gain_db": [db(loud / quiet) if quiet else None for quiet, loud in zip(low, high)]}
    window = slice(RELEASE-WINDOW, RELEASE)
    bins = [frequency * WINDOW // SAMPLE_RATE for frequency in BANDS]
    band_input = np.abs(np.fft.rfft(source[window], axis=0))[bins]
    band_output = np.abs(np.fft.rfft(output[window], axis=0))[bins]
    return {"check": "gain at three frequencies on a single multitone stimulus",
            "gain_by_frequency_db": {int(freq): [db(value) for value in ratios]
                                     for freq, ratios in zip(BANDS, band_output / band_input)}}


def pink_response(silence, output, edited):
    # Use Hann-windowed bands from a sustained, ungated section of the native output.
    width = 32_768
    section = silence[-width:].astype(float)
    section -= np.mean(section, axis=0)
    spectrum = np.abs(np.fft.rfft(section * np.hanning(width)[:, None], axis=0)) ** 2
    frequencies = np.fft.rfftfreq(width, 1 / SAMPLE_RATE)
    octaves = {}
    for freq in (125, 250, 500, 1000, 2000, 4000, 8000):
        values = spectrum[(frequencies >= freq) & (frequencies < 2 * freq)]
        octaves[freq] = np.sum(values, axis=0)
    return {"input_independent": np.array_equal(silence, output),
            "generated_on_silence": bool(np.any(silence)),
            "octave_power_db_relative_500_hz": {f: [db(np.sqrt(v / ref)) if ref else None
                for v, ref in zip(power, octaves[500])] for f, power in octaves.items()},
            "edited_minus_stock_rms_db": [db(a / b) if b else None
                                           for a, b in zip(rms(edited[-width:]), rms(section))]}


def check(program, prep, edit, library, output_dir, snare, rom):
    slot, algorithm = program["slot"], program["algorithm"]
    result = {key: program[key] for key in ("slot", "algorithm", "name")}
    result["preparation"] = prep
    if not prep or not prep["prepared"]:
        return {**result, "status": "startup-blocked"}
    descriptor = Path(prep["prepared"])
    stimulus = input_signal(algorithm, snare)
    inputs = stimulus.tolist()
    stock, evidence = render(descriptor, library, inputs)
    result["stock_run"] = evidence
    if stock is None:
        return {**result, "status": "stream-blocked"}
    silence, evidence = render(descriptor, library, [(0, 0)] * FRAMES)
    result["silence_run"] = evidence
    if silence is None:
        return {**result, "status": "silence-blocked"}
    result["status"] = "audio" if np.any(stock) else "zero-pcm"
    result["silence_peak_codes"] = np.max(np.abs(silence), axis=0).tolist()
    result["audio"] = stimulus_metrics(stock, silence)
    result["wcs_input_dependent"] = result["stock_run"]["wcs_sha256"] != evidence["wcs_sha256"]
    if algorithm != 120:
        result["effect"] = steady_response(algorithm, stimulus, stock)
    index, value = edit
    default = rom.integer(program["address"] + 16 + 2 * index)
    result["parameter"] = {"index": index, "default": default, "target": value, "frame": EDIT_FRAME}
    edited, evidence = render(descriptor, library, inputs, edit=edit)
    result["parameter"]["run"] = evidence
    if edited is not None:
        completion = evidence["parameter_done"]
        completed = len(completion) == 1 and completion[0][1:] == edit
        changed = np.flatnonzero(np.any(stock != edited, axis=1))
        result["parameter"].update(complete=completed, changed_frames=len(changed),
                                   first_changed_frame=int(changed[0]) if len(changed) else None)
        result["edited_audio"] = stimulus_metrics(edited, silence)
        if algorithm == 105 and index == 0:
            stock_times = result["audio"]["impulse_arrival_relative_frames"]
            edit_times = result["edited_audio"]["impulse_arrival_relative_frames"]
            measured = [edit_times[i][i] - stock_times[i][i] if edit_times[i][i] is not None and
                        stock_times[i][i] is not None else None for i in range(2)]
            expected = 4 * (value - default)
            result["parameter"].update(control="DLY", delay_shift_measured_frames=measured,
                                       delay_shift_expected_frames=expected, delay_shift_pass=measured == [expected] * 2)
        _, repeat = render(descriptor, library, inputs, block_size=257, edit=edit)
        result["parameter"]["repeatable"] = repeat == evidence
        if repeat != evidence:
            result["parameter"]["repeat_difference"] = {key: item for key, item in repeat.items()
                                                          if evidence.get(key) != item}
        if algorithm == 120:
            result["parameter"]["control"] = "LVL"
            result["effect"] = pink_response(silence, stock, edited)
    if result["status"] == "audio":
        for name, samples in (("stock", stock), ("edited", edited)):
            if samples is not None:
                path = output_dir / "wav" / f"{slot}-{name}.wav"
                write_wave(path, pcm24(samples.tolist()))
                result[f"{name}_wav"] = str(path)
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("plan", type=Path)
    parser.add_argument("capture", type=Path)
    parser.add_argument("library", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--snare", type=Path, default=ROOT / "analysis/local/audition-v410/00-dry-snare.wav")
    parser.add_argument("--slot", action="append")
    args = parser.parse_args()
    output = args.output.resolve()
    (output / "wav").mkdir(parents=True, exist_ok=True)
    edits, preparations = read_plan(args.plan), read_preparations([args.capture.resolve()])
    programs = [p for p in load_catalog()["programs"] if p["algorithm"] in DAB_FEEDBACK_ALGORITHMS]
    if args.slot:
        programs = [p for p in programs if p["slot"] in args.slot]
        if set(args.slot) != {p["slot"] for p in programs}:
            parser.error("Expected DAB feedback factory slots")
    if any(p["slot"] not in edits or edits[p["slot"]][0] < 0 for p in programs):
        parser.error("Each program needs one factory control probe")
    snare = np.asarray(load_wave(args.snare)[12_000:33_600]) // 2
    for name, algorithm in (("compressor", 105), ("frequency", 107)):
        write_wave(output / "wav" / f"dry-{name}.wav", pcm24(input_signal(algorithm, snare).tolist()))
    rom = Rom(ROOT / "roms/host-68008-v410.bin")
    report = {"firmware": "4.10", "sample_rate": SAMPLE_RATE, "frames": FRAMES, "input_impulses": IMPULSES,
              "snare_frame": SNARE, "experimental_prom": True, "capture": str(args.capture.resolve()),
              "library": str(args.library.resolve()), "binary_sha256": sha256(args.library.read_bytes()).hexdigest(),
              "plan_sha256": sha256(args.plan.read_bytes()).hexdigest(), "source_snare": str(args.snare.resolve()),
              "programs": []}
    columns = ("slot", "name", "algorithm", "status", "DAB reads", "changed frames", "repeatable", "fault")
    with (output / "presets.csv").open("w", newline="") as csvfile:
        writer = csv.writer(csvfile)
        writer.writerow(columns)
        for program in programs:
            slot = program["slot"]
            row = check(program, preparations.get(slot), edits[slot], args.library, output, snare, rom)
            report["programs"].append(row)
            report["counts"] = dict(Counter(item["status"] for item in report["programs"]))
            temporary = output / "report.tmp"
            temporary.write_text(json.dumps(report, indent=2) + "\n")
            temporary.replace(output / "report.json")
            parameter = row.get("parameter", {})
            stock = row.get("stock_run", {})
            writer.writerow((slot, program["name"], program["algorithm"], row["status"], sum(stock.get("reads", [])),
                             parameter.get("changed_frames"), parameter.get("repeatable"),
                             stock.get("failure", parameter.get("run", {}).get("failure", {})).get("message")))
            csvfile.flush()
            print(slot, program["name"], row["status"], parameter.get("changed_frames", ""), flush=True)


if __name__ == "__main__":
    main()
