"""Exercise every V4.10 built-in program on the live native controller."""

import argparse
from collections import Counter, defaultdict
import csv
import ctypes
from functools import lru_cache
from hashlib import sha256
import json
from math import cos, sin, tau
from pathlib import Path
import re

from src.catalog import ROOT, Rom, load_catalog
from src.experimental_prom import build_proms
from src.experimental_render import pcm24
from src.factory_smoke import board_gap, load_diagnostics, probes
from src.native_controller import EVENTS, Event, NativeController
from tools.verify_live_factory import EDIT_FRAME, IMPULSE_FRAME, SAMPLE_RATE, test_inputs


PRIMARY_WORDS = {2: 4, 3: 6, 6: 2, 103: 2, 104: 2, 37: 0}
SELECTED_EDITS = {"1.1": (4, 24), "2.1": (2, 31), "6.2": (6, 345), "6.7": (9, 506), "11.1": (2, 44),
                  "13.1": (2, 19), "15.1": (0, 1033), "17.0": (0, 0), "9.9": (0, 1), "17.9": (0, 8)}
BOUNDED_STARTUP = {18, 37, 130}
DAB_FEEDBACK_ALGORITHMS = {50, 105, 106, 107, 112, 120}
REVERB = {2, 6, 103, 104}
DECODE_FAILURES = (
    "unknown", "no coefficient latch", "unresolved Control PROM", "unresolved Coefficient PROM",
    "PROM state at the frame boundary", "multiply sequencing", "BCON or SC/ pin combination",
    "F or CI0/ pin combination", "input cycle without a WET driver", "simultaneous WET requests",
)


def builtins(catalog):
    algorithms = {a["id"]: a for a in catalog["algorithms"]}
    return [(p, board_gap(p, algorithms[p["algorithm"]])) for p in catalog["programs"]
            if algorithms[p["algorithm"]]["source"] == "host-rom"]


def write_plan(catalog, path, *, feedback_only=False):
    rom = Rom(ROOT / "roms" / "host-68008-v410.bin")
    values, groups = {}, defaultdict(list)
    for program, _ in builtins(catalog):
        slot = program["slot"]
        values[slot] = [rom.integer(program["address"] + 16 + 2 * index)
                        for index in range(program["parameters"])]
        groups[program["algorithm"]].append(slot)
    choices = {slot: (index, value) for slot, _, index, value in probes(catalog)}
    with path.open("w") as file:
        for program, gap in builtins(catalog):
            if gap:
                continue
            slot, algorithm = program["slot"], program["algorithm"]
            feedback = algorithm in DAB_FEEDBACK_ALGORITHMS
            if feedback_only and not feedback:
                continue
            index, value = choices[slot]
            preferred = PRIMARY_WORDS.get(algorithm)
            if preferred is not None and preferred < len(values[slot]):
                for variant in groups[algorithm]:
                    other = values[variant]
                    if preferred < len(other) and other[preferred] != values[slot][preferred]:
                        index, value = preferred, other[preferred]
                        break
            index, value = SELECTED_EDITS.get(slot, (index, value))
            if feedback:
                startup = "dab-feedback"
            else:
                startup = "bounded" if algorithm in BOUNDED_STARTUP else "main-loop"
            exercise_frames = 64_000 if algorithm == 37 else 12_000
            print(slot, index, value, exercise_frames, startup, file=file)


def read_plan(path):
    plan = {}
    for line in path.read_text().splitlines():
        if line.strip() and not line.startswith("#"):
            slot, index, value, _, _ = line.split()
            plan[slot] = (int(index), int(value))
    return plan


def read_preparations(captures):
    preparations = {}
    for capture in captures:
        with (capture / "prepared.tsv").open(newline="") as file:
            for row in csv.DictReader(file, delimiter="\t"):
                if row["detail"] is not None:
                    preparations[row["slot"]] = row
    return preparations


def describe_fault(error):
    message = str(error)
    match = re.search(r"HSP frame ([\da-f]+): WCS plan could not be decoded \(([\da-f]+)\)", message)
    if not match:
        return {"message": message}
    frame, packed = (int(word, 16) for word in match.groups())
    reason = packed >> 28
    result = {"message": message, "frame": frame, "hsp": (packed >> 27) & 1,
              "slot": (packed >> 20) & 127, "phase": "BCDA"[(packed >> 18) & 3],
              "reason": DECODE_FAILURES[reason] if reason < len(DECODE_FAILURES) else reason}
    if reason in (2, 3):
        result.update(prom_row=f"{(packed >> 9) & 511:03x}", undefined_mask=f"{packed & 511:02x}")
    return result


def end_state(engine, cpu):
    state = engine.snapshot(cpu)
    return {"pc": state.pc, "tick": state.tick, "instructions": state.instructions,
            "irq_count": state.irq_count, "irq_return": state.irq_return, "irq_pending": bool(state.irq_pending),
            "interruptible_at": state.interruptible_at, "ram_sha256": state.ram_digest(),
            "registers": list(state.registers[:state.register_count])}


def render(prepared, inputs, library, block_size=128, edit=None):
    engine = NativeController(prepared, build_proms(load_diagnostics()), library=library)
    output, parameter_done = [], []
    trace = sha256()
    done_event = EVENTS.index("parameter_done")
    for start in range(0, len(inputs), block_size):
        block = inputs[start:start + block_size]
        edits = ()
        if edit is not None and start <= EDIT_FRAME < start + len(block):
            edits = ((EDIT_FRAME - start, *edit),)
        try:
            samples, _ = engine.process(block, edits)
        except RuntimeError as error:
            raise RuntimeError(f"Block at frame {start}: {error}") from error
        output.extend(samples)
        events = engine.trace()
        trace.update(events)
        if edit is not None and not parameter_done and start + len(block) > EDIT_FRAME and events:
            for event in (Event * (len(events) // ctypes.sizeof(Event))).from_buffer_copy(events):
                if event.kind == done_event:
                    parameter_done.append([event.tick, event.address, event.value])
    samples, _ = engine.process(((0, 0),))
    output.extend(samples)
    trace.update(engine.trace())
    if len(output) != len(inputs):
        raise RuntimeError(f"Expected {len(inputs)} PCM frames, received {len(output)}")
    return output, {"pcm_sha256": sha256(pcm24(output)).hexdigest(), "bus_sha256": trace.hexdigest(),
                    "cpu": [end_state(engine, id) for id in (-1, 0, 1)],
                    "active_wcs_writes": [engine.lib.lex480_controller_wcs_writes(engine.board, id) for id in (0, 1)],
                    "parameter_done": parameter_done}


def waveform(samples, silence):
    result = {}
    for channel, values, silent in zip("LR", zip(*samples), zip(*silence)):
        signal = [sample - baseline for sample, baseline in zip(values, silent)]
        first = next((frame for frame, sample in enumerate(signal) if sample), None)
        peak = max(map(abs, signal))
        after_1ms = max(map(abs, signal[IMPULSE_FRAME + SAMPLE_RATE // 1000:]), default=0)
        tail = max(map(abs, signal[IMPULSE_FRAME + SAMPLE_RATE // 20:]), default=0)
        result[channel] = {"first_relative_frame": first - IMPULSE_FRAME if first is not None else None,
                           "difference_peak": peak, "peak_after_1ms": after_1ms, "peak_after_50ms": tail,
                           "clipped": sum(code in (-0x20000, 0x1ffff) for code in values)}
    return result


def pitch_frequency(values):
    def power(frequency):
        factor = 2 * cos(tau * frequency / SAMPLE_RATE)
        older = previous = 0.0
        for sample in values:
            older, previous = previous, sample + factor * previous - older
        return previous**2 + older**2 - factor * older * previous

    return max(range(970, 1031), key=power)


def observe_effect(program, prepared, library, waves, left, silence):
    slot, algorithm = program["slot"], program["algorithm"]
    if slot == "8.3":
        tone = tuple((code, code) for frame in range(72_000)
                     for code in (round(0x2000 * sin(tau * 1000 * frame / SAMPLE_RATE)),))
        samples, run = render(prepared, tone, library)
        frequencies = [pitch_frequency(values) for values in zip(*samples[-SAMPLE_RATE:])]
        shift = abs(min(frequencies) - 990) <= 2 and abs(max(frequencies) - 1010) <= 2
        return {"check": "1% up and down", "input_hz": 1000, "output_hz": frequencies, "observed": shift,
                "pcm_sha256": run["pcm_sha256"]}
    if algorithm in REVERB:
        tail = all(any(values["peak_after_50ms"] >= 4 for values in channels.values()) for channels in waves.values())
        return {"check": "input-dependent tail after 50 ms", "observed": tail}
    if algorithm == 3:
        delay = all(any(values["peak_after_1ms"] >= 4 for values in channels.values()) for channels in waves.values())
        return {"check": "delayed input-dependent response", "observed": delay}
    if algorithm == 37:
        offset = 511
        zeros = stimuli(len(silence))[0]
        shifted_input = zeros[:IMPULSE_FRAME + offset] + ((0x8000, 0),) + zeros[IMPULSE_FRAME + offset + 1:]
        shifted, _ = render(prepared, shifted_input, library)
        aligned = zip(left[IMPULSE_FRAME:-offset], shifted[IMPULSE_FRAME + offset:],
                      silence[IMPULSE_FRAME:-offset], silence[IMPULSE_FRAME + offset:])
        variation = any(abs((a[0] - x[0]) - (b[0] - y[0])) >= 16 or
                        abs((a[1] - x[1]) - (b[1] - y[1])) >= 16 for a, b, x, y in aligned)
        return {"check": "time-dependent impulse response", "observed": variation, "input_shift_frames": offset}
    if program["bank"] == 7:
        return {"check": "sampler record/playback requires the native record and play controls"}
    if slot == "17.0":
        return {"check": "binaural crossfeed", "observed": waves["left"]["R"]["difference_peak"] > 0 and
                waves["right"]["L"]["difference_peak"] > 0}
    return {"check": "additional program-specific criterion required"}


@lru_cache(maxsize=3)
def stimuli(frames):
    return test_inputs(frames)


def check_program(program, gap, prep, edit, library):
    row = {key: program[key] for key in ("slot", "name", "algorithm")}
    if gap:
        return {**row, "stock": "hardware-blocked", "reason": gap}
    if prep is None:
        return {**row, "stock": "preparation-missing"}
    row["preparation"] = prep
    if not prep["prepared"]:
        return {**row, "stock": "startup-blocked"}
    prepared = Path(prep["prepared"])
    frames = 144_000 if program["bank"] in (6, 7) else 64_000
    row["frames"] = frames
    silence, left, right = stimuli(frames)
    stimulus = "silence"
    try:
        silent, silent_run = render(prepared, silence, library)
        stimulus = "left"
        wet_l, left_run = render(prepared, left, library)
        stimulus = "right"
        wet_r, right_run = render(prepared, right, library)
    except (OSError, ValueError, RuntimeError) as error:
        return {**row, "stock": "stream-blocked", "stimulus": stimulus, "failure": describe_fault(error)}
    waves = {"left": waveform(wet_l, silent), "right": waveform(wet_r, silent)}
    row.update(stock="rendered", silence_peak=max(abs(code) for pair in silent for code in pair),
               input_sensitive={"left": wet_l != silent, "right": wet_r != silent}, response=waves,
               stock_runs={"silence": silent_run, "left": left_run, "right": right_run})
    try:
        _, repeat = render(prepared, left, library, block_size=257)
        row["stock_repeatable"] = repeat == left_run
        row["effect"] = observe_effect(program, prepared, library, waves, wet_l, silent)
    except (OSError, ValueError, RuntimeError) as error:
        row["additional_check_error"] = describe_fault(error)
    row["parameter"] = {"status": "no factory variant value"}
    if edit[0] >= 0:
        row["parameter"] = {"word": edit[0], "value": edit[1], "frame": EDIT_FRAME}
        try:
            changed, edited = render(prepared, left, library, block_size=257, edit=edit)
            done = edited["parameter_done"]
            complete = len(done) == 1 and done[0][1:] == list(edit)
            status = ("pcm-changed" if changed != wet_l else "pcm-equal") if complete else "incomplete"
            difference = next((frame for frame, (a, b) in enumerate(zip(changed, wet_l)) if a != b), None)
            row["parameter"].update(status=status, first_changed_frame=difference, run=edited,
                                    edited_channels=waveform(changed, silent))
            if status == "pcm-changed":
                _, repeat = render(prepared, left, library, block_size=128, edit=edit)
                row["parameter"]["repeatable"] = edited == repeat
        except (OSError, ValueError, RuntimeError) as error:
            row["parameter"].update(status="stream-blocked", failure=describe_fault(error))
    return row


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="action", required=True)
    plan = commands.add_parser("plan")
    plan.add_argument("output", type=Path)
    plan.add_argument("--feedback-only", action="store_true")
    check = commands.add_parser("check")
    check.add_argument("plan", type=Path)
    check.add_argument("output", type=Path)
    check.add_argument("--capture", type=Path, action="append", required=True)
    check.add_argument("--library", type=Path, required=True)
    check.add_argument("--slot", action="append")
    check.add_argument("--resume", action="store_true")
    args = parser.parse_args(argv)
    catalog = load_catalog()
    if args.action == "plan":
        write_plan(catalog, args.output, feedback_only=args.feedback_only)
        return
    edits, preparations = read_plan(args.plan), read_preparations(args.capture)
    programs = builtins(catalog)
    if args.slot:
        programs = [(p, gap) for p, gap in programs if p["slot"] in args.slot]
        if len(programs) != len(set(args.slot)):
            parser.error("Expected built-in program slots")
    args.output.parent.mkdir(parents=True, exist_ok=True)
    report = {"firmware": catalog["firmware"], "experimental_prom": True, "sample_rate": SAMPLE_RATE,
              "impulse_frame": IMPULSE_FRAME, "block_sizes": [128, 257], "captures": [str(d) for d in args.capture],
              "plan_sha256": sha256(args.plan.read_bytes()).hexdigest(),
              "capture_sha256": [sha256((d / "prepared.tsv").read_bytes()).hexdigest() for d in args.capture],
              "selected": [p["slot"] for p, _ in programs], "library": str(args.library),
              "binary_sha256": sha256(args.library.read_bytes()).hexdigest(), "programs": []}
    if args.resume:
        previous = json.loads(args.output.read_text())
        metadata = ("firmware", "plan_sha256", "captures", "capture_sha256", "selected", "binary_sha256")
        if any(previous.get(key) != report[key] for key in metadata):
            parser.error("Resume requires the same plan, captures, slots and native library")
        report["programs"] = previous["programs"]
        if [row["slot"] for row in report["programs"]] != report["selected"][:len(report["programs"])]:
            parser.error("Existing report does not match the ordered slot prefix")
    for program, gap in programs[len(report["programs"]):]:
        slot = program["slot"]
        row = check_program(program, gap, preparations.get(slot), edits.get(slot, (-1, 0)), args.library)
        report["programs"].append(row)
        report["stock_counts"] = dict(Counter(p["stock"] for p in report["programs"]))
        temporary = args.output.with_suffix(".tmp")
        temporary.write_text(json.dumps(report, indent=2) + "\n")
        temporary.replace(args.output)
        print(slot, program["name"], row["stock"], row.get("parameter", {}).get("status", ""), flush=True)


if __name__ == "__main__":
    main()
