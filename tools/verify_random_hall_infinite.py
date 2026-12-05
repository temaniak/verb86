"""Verify Random Hall Infinite, release and repeat through the internal AU host."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import tempfile

import numpy as np

from tools.build_factory_reverbs import CANDIDATE, ROOT
from tools.verify_factory_reverbs import host_run
from tools.verify_hall_tail_quality import RATE, wav


def frame(seconds):
    return round(seconds * RATE)


def chord(length):
    time = np.arange(length) / RATE
    beat = time % 0.115
    envelope = np.exp(-9 * beat) * np.minimum(1, beat * 500)
    stereo = []
    for tuning in (1, 1.008):
        phases = 2 * np.pi * tuning * time
        stereo.append(envelope * (24000 * np.sin(155 * phases) + 12000 * np.sin(230 * phases)
                                  + 6000 * np.sin(471 * phases)))
    return np.rint(np.column_stack(stereo)).astype("<i4")


def add_hit(signal, seconds):
    at = frame(seconds)
    signal[at] = 55000, -43000
    signal[at + 79] = -32000, 17000


def measure(signal, start, end):
    samples = signal[frame(start):frame(end)].astype(float)
    return dict(ac_rms=np.std(samples, axis=0).tolist(), peak=int(np.max(np.abs(samples))))


def verify(candidate, out, slot):
    presets = json.loads((candidate / "catalog.json").read_text())
    preset = next(row for row in presets if row["slot"] == slot and row["algorithm"] == 0x67)
    rt = preset["parameter_ids"]["2"]
    mix = preset["parameter_ids"]["1"]
    signal = np.zeros((frame(42), 2), dtype="<i4")
    signal[4096:frame(5.025)] = chord(frame(5.025) - 4096)
    second_entry = frame(23.05) + 4096 - frame(.085)
    signal[second_entry:frame(25.025)] = chord(frame(25.025) - second_entry)
    with_frozen_hits = signal.copy()
    for at in (20, 40):
        add_hit(with_frozen_hits, at)
    with_release_hit = signal.copy()
    add_hit(with_release_hit, 21.8)

    def commands(block):
        steps = [(0, f"preset {preset['number']}"), (0, "init 0"), (0, "rom-read 2 1")]
        for at, parameter, value in ((5, rt, 64), (19, mix, 191), (19.5, mix, 255), (21, rt, 43), (25, rt, 64)):
            start, offset = divmod(frame(at), block)
            steps.append((start * block, f"schedule-edit {parameter} {offset} {value}"))
            steps.append(((start + 1) * block, f"get {parameter} {value}"))
            if parameter == rt and value == 64:
                steps.extend([((start + 1) * block, f"label {rt} INFINITE"),
                              ((start + 1) * block, "tail-at-least 86400")])
        return steps

    with tempfile.TemporaryDirectory(prefix="480l-infinite-au-") as temp:
        work = Path(temp)
        selection = work / "rom.txt"
        selection.write_text(str(ROOT / "roms/480L-v410.zip"))
        environment = dict(os.environ, LEX480_ROM_SELECTION_FILE=str(selection))

        def render(name, source, block=128):
            return host_run(candidate, work / name, source, commands(block), block=block, env=environment)[0]

        sustained = render("control", signal)
        frozen_hits = render("frozen-hits", with_frozen_hits)
        live_hit = render("release-hit", with_release_hit)
        larger_blocks = render("larger-blocks", signal, block=256)

    held = {str(at): measure(sustained, at, at + .35) for at in (12, 18.3, 19.1, 20.2, 33, 39, 41)}
    wet_after_release = measure(live_hit - sustained, 21.84, 22.5)
    checks = {
        "ac_sustain": all(min(window["ac_rms"]) > 100 for window in held.values()),
        "post_freeze_hits_do_not_enter_reverb": bool(np.array_equal(sustained, frozen_hits)),
        "new_wet_after_release": min(wet_after_release["ac_rms"]) > 20,
        "pcm_matches_128_and_256": bool(np.array_equal(sustained, larger_blocks)),
    }
    binary = candidate / "Lexicon480LProbe.component/Contents/MacOS/Lexicon480LProbe"
    result = dict(au_sha256=hashlib.sha256(binary.read_bytes()).hexdigest(), slot=slot, sample_rate=RATE,
                  frames=len(sustained), held=held, wet_after_release=wet_after_release, checks=checks)
    out.mkdir(parents=True, exist_ok=True)
    wav(out / "infinite.wav", sustained)
    (out / "report.json").write_text(json.dumps(result, indent=2) + "\n")
    print(slot, checks, flush=True)
    return all(checks.values())


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path, default=CANDIDATE)
    parser.add_argument("--slots", nargs="+", default=["11.1", "14.0"])
    args = parser.parse_args()
    results = [verify(args.out.resolve(), args.out / "infinite-audit" / slot, slot) for slot in args.slots]
    raise SystemExit(0 if all(results) else 1)
