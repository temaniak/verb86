"""Exercise the V4.10 factory EQs and the 60 Hz notch on the live native board."""

import argparse
from hashlib import sha256
import json
from pathlib import Path

import numpy as np

from src.experimental_prom import build_proms, write_provenance
from src.experimental_render import pcm24, write_wave
from src.factory_smoke import load_diagnostics
from src.native_controller import NativeController
from tools.verify_dabrd import BusEvidence, FULL_SCALE
from tools.verify_live_corpus import SAMPLE_RATE, describe_fault, end_state, read_plan, read_preparations


SLOTS = ("9.7", "9.8", "9.9")
FREQUENCIES = (40, 50, 55, 59, 60, 61, 65, 75, 120, 250, 750, 1000, 1300, 4000)
FRAMES = 4 * SAMPLE_RATE
EDIT_FRAME = 2 * SAMPLE_RATE + 17


def stream(prepared, library, inputs, block_size=128, edit=None, provenance=None):
    tables = build_proms(load_diagnostics(), wide_multiply=True)
    engine = NativeController(prepared, tables, library=library)
    evidence = BusEvidence()
    samples = []
    for frame in range(0, len(inputs) + 1, block_size):
        # A final zero input lets the last original WCS word retire.
        block = inputs[frame:frame + block_size]
        if len(block) < block_size:
            block = [*block, (0, 0)]
        edits = ((EDIT_FRAME - frame, *edit),) if edit and frame <= EDIT_FRAME < frame + len(block) else ()
        try:
            output, _ = engine.process(block, edits)
        except RuntimeError as error:
            evidence.record(engine.trace())
            return None, {**evidence.summary(), "failure": describe_fault(error)}
        evidence.record(engine.trace())
        samples.extend(output)
        if len(samples) == len(inputs):
            break
    assert len(samples) == len(inputs)
    if provenance is not None:
        write_provenance(provenance, tables, engine.used)
    return np.asarray(samples), {**evidence.summary(), "pcm_sha256": sha256(pcm24(samples)).hexdigest(),
                                 "cpu": [end_state(engine, index) for index in (-1, 0, 1)]}


def level(values):
    return [int(np.max(np.abs(channel))) for channel in values.T]


def clipped(samples):
    return ((samples == -FULL_SCALE) | (samples == FULL_SCALE - 1)).sum(axis=0).tolist()


def gains(source, output, frequencies, stop):
    window = slice(stop - SAMPLE_RATE, stop)
    dry = np.abs(np.fft.rfft(source[window], axis=0))
    wet = np.abs(np.fft.rfft(output[window], axis=0))
    return {f: [round(float(20 * np.log10(wet[f, i] / dry[f, i])), 3) if wet[f, i] > 0 else None
                for i in range(2)] for f in frequencies}


def notch_measurement(prepared, library, directory):
    # Separate coherent tones on either side of the centre catch a narrow dip
    # that would be missed by only measuring the nominal frequency.
    tones = (50, 57, 58, 59, 60, 61, 62, 63, 70, 1000)
    time = np.arange(2 * SAMPLE_RATE) / SAMPLE_RATE
    per_tone = {}
    for frequency in tones:
        wave = np.rint(16000 * np.sin(2 * np.pi * frequency * time)).astype(np.int32)
        source = np.column_stack((wave, wave))
        audio, evidence = stream(prepared, library, source.tolist(), block_size=257)
        if audio is None:
            return {"status": "blocked", "failed_hz": frequency, **evidence}
        per_tone[frequency] = {"gain_db": gains(source, audio, (frequency,), len(time))[frequency],
                               "clipped": clipped(audio), "peak": level(audio), "pcm_sha256": evidence["pcm_sha256"]}
        if frequency == 60:
            write_wave(directory / "dry-60Hz.wav", pcm24(source.tolist()))
            write_wave(directory / "9.8-60Hz-experimental.wav", pcm24(audio.tolist()))
    centers = per_tone[60]["gain_db"]
    passband = [per_tone[frequency]["gain_db"] for frequency in (50, 70, 1000)]
    # This gate detects a clear notch, with margin for a non-calibrated emulator.
    # The factory reference for the depth is -36 dB (Q=32).
    observed = (all(value is not None and abs(value) <= 3 for gains_db in passband for value in gains_db) and
                all(center is None or center <= -18 for center in centers) and
                all(not any(tone["clipped"]) for tone in per_tone.values()))
    factory_depth = observed and all(center is not None and abs(center + 36) <= 3 for center in centers)
    return {"status": "observed" if observed else "unconfirmed", "reference_center_hz": 60,
            "reference_gain_db": -36, "reference_q": 32,
            "factory_depth_within_3_db": factory_depth, "per_tone": per_tone}


def routing(prepared, library):
    outputs = {}
    for label, channel in (("left_only", 0), ("right_only", 1), ("silence", None)):
        samples = np.zeros((12_288, 2), dtype=np.int32)
        if channel is not None:
            samples[2048, channel] = 16384
        pcm, evidence = stream(prepared, library, samples.tolist())
        outputs[label] = evidence["failure"] if pcm is None else {
            "peak_codes": level(pcm), "identical_channels": bool(np.array_equal(pcm[:, 0], pcm[:, 1])),
            "pcm_sha256": evidence["pcm_sha256"],
        }
    return outputs


def check(slot, prep, edit, source, library, directory):
    row = {"slot": slot, "preparation": prep}
    if not prep or not prep.get("prepared"):
        return {**row, "status": "startup-blocked"}
    prepared = Path(prep["prepared"])
    routes = routing(prepared, library)
    left = routes["left_only"].get("peak_codes", [0, 0])
    right = routes["right_only"].get("peak_codes")
    mono = slot == "9.9"
    if mono:
        expected_route = left[0] > 0 and routes["left_only"]["identical_channels"] and right == [0, 0]
    else:
        expected_route = left[0] > 0 and left[1] == 0 and right is not None and right[0] == 0 and right[1] > 0
    row.update(routing=routes, routing_ok=expected_route and routes["silence"].get("peak_codes") == [0, 0])
    parms = None if edit is None else {"index": edit[0], "value": edit[1], "frame": EDIT_FRAME}
    row["parameter"] = parms
    inputs = source.tolist()
    main, evidence = stream(prepared, library, inputs, edit=edit, provenance=directory / f"{slot}-prom.csv")
    row["run"] = evidence
    if main is None:
        return {**row, "status": "stream-blocked"}
    reference_source = source[:, (0, 0)] if mono else source
    row.update(status="audio" if np.any(main) else "zero-pcm", peak_codes=level(main), clipped=clipped(main),
               near_rail=(np.abs(main) >= FULL_SCALE - 2).sum(axis=0).tolist(),
               gains_before_edit_db=gains(reference_source, main, FREQUENCIES, EDIT_FRAME - 17),
               gains_after_edit_db=gains(reference_source, main, FREQUENCIES, len(source)))
    _, repeat = stream(prepared, library, inputs, block_size=257, edit=edit)
    row["repeatable"] = repeat == evidence
    if parms is not None:
        stock, reference = stream(prepared, library, inputs)
        row["stock_run"] = reference
        completed = evidence["parameter_done"]
        parms["complete"] = len(completed) == 1 and completed[0][1:] == edit
        if stock is not None:
            changes = np.flatnonzero(np.any(stock != main, axis=1))
            parms.update(pcm_changed=bool(len(changes)), changed_frames=len(changes),
                         first_changed_frame=int(changes[0]) if len(changes) else None)
    if slot == "9.8":
        row["notch"] = notch_measurement(prepared, library, directory)
    if row["status"] == "audio":
        write_wave(directory / f"{slot}-experimental.wav", pcm24(main.tolist()))
    return row


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("plan", "capture", "library", "output"):
        parser.add_argument(name, type=Path)
    args = parser.parse_args(argv)
    args.output.mkdir(parents=True, exist_ok=True)
    plan = read_plan(args.plan)
    if any(slot not in plan or plan[slot][0] < 0 for slot in SLOTS):
        parser.error("The plan must supply one edit for each EQ")
    capture = read_preparations([args.capture.resolve()])
    time = np.arange(FRAMES) / SAMPLE_RATE
    angles = np.random.default_rng(945).uniform(0, 2*np.pi, len(FREQUENCIES))
    carrier = sum(1300 * np.sin(2*np.pi*f*time + angle) for f, angle in zip(FREQUENCIES, angles))
    inputs = np.rint(np.column_stack((carrier, 0.75 * carrier))).astype(np.int32)
    write_wave(args.output / "dry.wav", pcm24(inputs.tolist()))
    report = {"firmware": "4.10", "sample_rate": SAMPLE_RATE, "block_sizes": [128, 257],
              "experimental_wide_multiply": True, "capture": str(args.capture.resolve()),
              "binary_sha256": sha256(args.library.read_bytes()).hexdigest(), "programs": []}
    for slot in SLOTS:
        row = check(slot, capture.get(slot), plan.get(slot), inputs, args.library, args.output)
        report["programs"].append(row)
        (args.output / "report.json").write_text(json.dumps(report, indent=2) + "\n")
        print(slot, row["status"], row.get("repeatable"), row.get("notch", {}).get("status", ""), flush=True)
    complete = all(row["status"] == "audio" and row["routing_ok"] and row.get("repeatable") and
                   row.get("parameter", {}).get("pcm_changed") and row["parameter"]["complete"] and
                   not any(row["near_rail"]) and row.get("notch", {}).get("status", "observed") == "observed"
                   for row in report["programs"])
    return 0 if complete else 1


if __name__ == "__main__":
    raise SystemExit(main())
