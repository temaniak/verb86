"""Audit V4.10 factory controls at 48 kHz / 256 against native edits and the AU."""
import argparse
import csv
import ctypes as ct
import json
from math import log10
from pathlib import Path
import struct

import numpy as np

from src.experimental_prom import build_proms
from src.factory_smoke import load_diagnostics
from src.native_controller import Event, NativeController, EVENTS
from tools.verify_au_probe import render, SELECT_PROGRAM


ROOT = Path("analysis/local/controller-aot-v410/larc-v410")
RUN = ROOT.parent / "larc-all-v410"
HIT = 16000
BLOCK = 256
FRAMES = 89600
SILENCE = (0, 0)
# Archive one independent edit per word. Echo times require their own voice
# enabled in both halves of the comparison. Program Size has a separate bus capture.
HALL = {1: 100, 2: 20, 3: 2, 4: 24, 5: 80, 6: 22,
        **{i: 28 if i % 2 else 18 for i in range(7, 19)},
        19: 9, 20: 18, 21: 5, 22: 35, 23: 13}
DELAY = {0: 106, 1: 106, 2: 80, 3: 80, 4: 106, 5: 106, 6: 345, 7: 720,
         8: 2400, 9: 4800, 10: 12, 11: 25, 12: 149, 13: 54, 14: 99, 15: 99,
         16: 56, 17: 56, 18: 10, 19: 10, 20: 100}
# Stable public AU IDs. The A/B host sends physical values taken from LARC,
# independently of the component's conversion code.
AU = ({4: 0, 2: 3, 6: 4, 5: 5, 19: 13, 3: 14, 20: 15, 21: 16, 22: 17, 23: 18, 1: 19,
       8: 20, 10: 21, 12: 22, 14: 23, 16: 24, 18: 25, 7: 26, 9: 27, 11: 28, 13: 29, 15: 30, 17: 31},
      {6: 2, 7: 6, 8: 9, 9: 10, 12: 7, 13: 8, 14: 11, 15: 12, 0: 32, 1: 33, 18: 34, 19: 35,
       16: 36, 17: 37, 2: 38, 3: 39, 4: 40, 5: 41, 10: 42, 11: 43, 20: 44})


def native(prepared, library, proms, frames, edits):
    unit = NativeController(prepared, proms, library=library)
    samples, completed = [(0, 0)], []
    for frame in range(0, len(frames) + 1, BLOCK):
        block = frames[frame:frame + BLOCK]
        if frame + len(block) == len(frames) and len(block) < BLOCK:
            block = (*block, SILENCE)
        local = [(at - frame, index, value) for at, index, value in edits if frame <= at < frame + len(block)]
        audio, _ = unit.process(block, local)
        samples.extend(audio)
        if edits and len(completed) < len(edits):
            events = unit.trace()
            for event in (Event * (len(events) // ct.sizeof(Event))).from_buffer_copy(events):
                if EVENTS[event.kind] == "parameter_done":
                    completed.append([event.address, event.value, event.tick])
    if [v[:2] for v in completed] != [[index, value] for _, index, value in edits]:
        raise ValueError(f"Original parameter handler did not finish: {completed}")
    return np.asarray(samples, dtype=np.int32), completed


def signal(frames, hit=HIT):
    return (SILENCE,) * hit + ((0x10000, 0x8000),) + (SILENCE,) * (frames - hit - 1)


def metrics(stock, edited):
    got = edited[HIT:].astype(np.float64)
    ref = stock[HIT:].astype(np.float64)
    delta = got - ref
    phase = slice(7000, 21000)
    late = slice(36800, 68000)
    def ac_energy(x):
        ac = x - x.mean(axis=0)
        return float(np.sum(ac*ac))
    def ratio(a, b):
        return round(10*log10(a/b), 3) if a > 0 and b > 0 else None
    def centroid(x):
        e = np.square(x[:16000]).sum(axis=1)
        return round(float(e @ np.arange(len(e)) / e.sum() / 48), 3) if e.sum() else None
    return {
        "first_nonzero": [int(v[0]) if len(v) else None for v in (np.flatnonzero(got[:, ch]) for ch in (0, 1))],
        "first_difference": [int(v[0]) if len(v) else None for v in (np.flatnonzero(delta[:, ch]) for ch in (0, 1))],
        "peak_difference": np.abs(delta).max(axis=0).astype(int).tolist(),
        "early_difference_relative_db": ratio(ac_energy(delta[phase]), ac_energy(ref[phase])),
        "late_ac_change_db": ratio(ac_energy(got[late]), ac_energy(ref[late])),
        "centroid_first_333ms_stock_edit_ms": [centroid(ref), centroid(got)],
    }


def au_input_value(board, index, word, scales):
    display = scales[index][word]
    if board == 0:
        if index == 2: return float(display.split()[1])
        if index == 3: return float(display.split()[1])
        if index == 4 or index in range(7, 19, 2): return float(display)
        return word
    if index in (6, 7, 8, 9): return float(display.split()[0])
    if index in (12, 13, 14, 15): return int(display.replace(" ", ""))
    if index == 20: return float(display)
    return word


def host_event(at, id_, value):
    bits, = struct.unpack("<I", struct.pack("<f", value))
    return at, 0x10000 + id_, bits


def verify_effects(rows):
    edits = {(row["program"], row["index"]): row for row in rows if "index" in row}
    for key, row in edits.items():
        if row.get("error") or not row.get("changed") or not row.get("parameter_done"):
            raise ValueError(f"{key}: {row.get('error', 'no completed edit with a PCM change')}")
    if edits["hall", 2]["late_ac_change_db"] >= -6:
        raise ValueError("Shortening RT Mid did not reduce the late energy by 6 dB")
    for index in (5, 6):
        before, after = edits["hall", index]["centroid_first_333ms_stock_edit_ms"]
        if after >= before - 10:
            raise ValueError(f"Hall word {index} did not move early energy towards the impulse")
    # Archive onsets include the one-frame AU delay. Moving DL2 by 335
    # positions advances the read distance of the right tap by 1340 frames.
    if edits["delay", 7]["first_nonzero"] != [1254, 1542 + 1340]:
        raise ValueError("DL2 did not move the first right repeat independently")
    for index in (12, 13):
        first_before, first_after = edits["delay", index]["first_peak_stock_edit"]
        before, after = edits["delay", index]["second_peak_stock_edit"]
        if first_before != first_after or before <= 0 or abs(after) <= before or (after < 0) != (index == 13):
            raise ValueError(f"Delay feedback word {index} changed the wrong repeat, gain or polarity")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, default=ROOT)
    parser.add_argument("--run", type=Path, default=RUN, help="Local build and results, outside the archived 1.2.0 run")
    parser.add_argument("--au", action="store_true", help="Render exposed controls through the AU and compare to firmware")
    args = parser.parse_args()
    root = args.root
    build = args.run / "candidate"
    host = build.resolve() / "au-probe-smoke"
    binary = build.resolve() / "Lexicon480LProbe.component/Contents/MacOS/Lexicon480LProbe"
    proms = build_proms(load_diagnostics())
    output = args.run / ("coreaudio-controls" if args.au else "native-controls")
    output.mkdir(parents=True, exist_ok=True)
    frames = signal(FRAMES)
    report = []
    for board, (name, trial, folder) in enumerate((("hall", HALL, "hall-controls"), ("delay", DELAY, "delay-lines"))):
        prepared = Path(json.loads((root / folder / "report.json").read_text())["prepared"])
        layout = list(csv.DictReader((root / "maps" / f"layout-{board+2}.tsv").open(), delimiter="\t"))
        with (root / "maps" / f"scales-{board+2}.tsv").open() as stream:
            scales = {}
            for row in csv.DictReader(stream, delimiter="\t"):
                scales.setdefault(int(row["index"]), []).append(row["display"])
        cache = {}
        for index, word in trial.items():
            prerequisite = ((512, index+1, 18),) if board == 0 and index in range(7, 19, 2) else ()
            key = (board, prerequisite)
            if key not in cache:
                cache[key], _ = native(prepared, binary, proms, frames, prerequisite)
            stock = cache[key]
            row = {"program": name, "index": index, "word": word, "larc": scales[index][word],
                   "baseline_edits": prerequisite}
            report.append(row)
            try:
                edited, done = native(prepared, binary, proms, frames, (*prerequisite, (2048, index, word)))
                row.update(metrics(stock, edited), parameter_done=done, changed=bool(np.any(edited != stock)))
                if args.au:
                    value = au_input_value(board, index, word, scales)
                    edits = [(0, SELECT_PROGRAM, 1)] if board else []
                    for at, idx, w in prerequisite:
                        edits.append(host_event(at, AU[board][idx], au_input_value(board, idx, w, scales)))
                    edits.append(host_event(2048, AU[board][index], value))
                    samples, stats = render(host, binary, output, BLOCK, f"{name}-word-{index}", frames, edits)
                    if stats["host_route"] != "component-registration":
                        raise ValueError("This audit requires process-local Core Audio registration")
                    if not np.array_equal(edited, samples) or not row["changed"]:
                        raise ValueError("AU disagrees with native firmware or edit has no measurable effect")
                    row.update(au=stats, au_value=value)
                if board and index in (12, 13):
                    ch = index - 12
                    period = (1253, 1541)[ch]
                    row["first_peak_stock_edit"] = [int(x[HIT+period+1,ch]) for x in (stock, edited)]
                    row["second_peak_stock_edit"] = [int(x[HIT+period*2+1,ch]) for x in (stock, edited)]
            except (RuntimeError, ValueError) as error:
                row["error"] = str(error)
            print(name, index, row.get("error", row.get("peak_difference")), flush=True)
        if args.au:
            limits = []
            # Preserve the twelve 1.2.0 audio endpoint regressions. The independent
            # LARC state audit also tests every position of the expanded surface.
            for high in (False, True):
                events = ([(0, SELECT_PROGRAM, 1)] if board else [])
                steps = []
                for n, (idx, id_) in enumerate((idx, id_) for idx, id_ in AU[board].items() if id_ <= 12):
                    count = next(int(r["positions"]) for r in layout if int(r["index"]) == idx)
                    w = count-1 if high else 0
                    at = (n+1)*2048
                    steps.append((at, idx, w))
                    events.append(host_event(at, id_, au_input_value(board, idx, w, scales)))
                test_frames = signal(FRAMES, 22000)
                expected, completed = native(prepared, binary, proms, test_frames, steps)
                samples, stats = render(host, binary, output, BLOCK, f"{name}-{'maximum' if high else 'minimum'}", test_frames, events)
                if not np.array_equal(samples, expected): raise ValueError("Endpoint PCM mismatch")
                limits.append(dict(high=high, parameter_done=completed, au=stats))
            report.append(dict(program=name, boundaries=limits))
    (output / "report.json").write_text(json.dumps(report, indent=2)+"\n")
    verify_effects(report)


if __name__ == "__main__":
    main()
