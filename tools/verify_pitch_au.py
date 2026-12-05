"""Verify the six V4.10 Pitch Effects slots through the AU render entry point."""

import argparse
import csv
import hashlib
import json
import os
from pathlib import Path
import tempfile

import numpy as np

from src.experimental_render import pcm24, write_wave
from tools.build_factory_reverbs import CANDIDATE, PITCH_LARC, ROOT
from tools.verify_factory_reverbs import host_run

RATE = 48000
EDIT = 16384
STEP = 49152


def tone(frames):
    samples = np.zeros((frames, 2), dtype="<i4")
    samples[4096:] = np.rint(8192 * np.sin(2 * np.pi * 1000 / RATE * np.arange(frames - 4096)))[:, None]
    return samples


def peak_frequency(pcm):
    spectrum = np.abs(np.fft.rfft(pcm * np.hanning(len(pcm))[:, None], axis=0))
    magnitudes = np.log(np.maximum(spectrum, 1e-12))
    peaks = np.argmax(magnitudes[1:], axis=0) + 1
    result = []
    for channel, index in enumerate(peaks):
        a, b, c = magnitudes[index-1:index+2, channel]
        result.append((index + (a - c) / (2 * (a + c - 2 * b))) * RATE / len(pcm))
    return [round(f, 3) for f in result]


def verify(out, intel=False):
    presets = json.loads((out / "catalog.json").read_text())
    pitch = {p["slot"]: (position, p) for position, p in enumerate(presets) if p["algorithm"] == 0x12}
    assert set(pitch) == {f"8.{index}" for index in range(1, 7)}
    with (PITCH_LARC / "pitch-labels.tsv").open() as stream:
        labels = {int(word): text for word, text in csv.reader(stream, delimiter="\t")}
    with (PITCH_LARC / "pitch-interval.tsv").open() as stream:
        intervals = {(int(coarse), int(fine)): int(step) for coarse, fine, step in csv.reader(stream, delimiter="\t")}
    with (PITCH_LARC / "pitch-glide.tsv").open() as stream:
        glide = {int(word): int(step) for word, step in csv.reader(stream, delimiter="\t")}

    def defaults(position, preset):
        checks = [f"get {identifier} {preset['words'][int(index)]}" for index, identifier in preset["parameter_ids"].items()]
        checks = [f"program {position}", "init 0", "rom-read 2 1", f"present {preset['number']}", "count 39", *checks]
        return [(0, command) for command in checks]

    with tempfile.TemporaryDirectory(prefix="lex480-pitch-") as name:
        work = Path(name)
        selection = work / "rom.txt"
        selection.write_text(str(ROOT / "roms/480L-v410.zip"))
        environment = dict(os.environ, LEX480_ROM_SELECTION_FILE=str(selection))
        signal = tone(65536)
        result = {"sample_rate": RATE, "slots": {}}
        for slot, (position, preset) in pitch.items():
            plan = defaults(position, preset)
            settings = [(EDIT + 512, f"get {identifier} {preset['words'][int(index)]}")
                        for index, identifier in preset["parameter_ids"].items()]
            rendered = {}
            for block in (128, 256):
                for action in (False, True):
                    commands = plan if not action else [*plan, (EDIT, "pitch-sync 1"), *settings]
                    directory = work / f"{slot}-{block}-{action}"
                    pcm, _ = host_run(out, directory, signal, commands, env=environment, block=block)
                    rendered[block, action] = pcm
            stock, after = rendered[128, False], rendered[128, True]
            assert np.any(stock) and np.any(stock != signal)
            assert np.array_equal(stock[:EDIT], after[:EDIT])
            assert np.array_equal(stock, rendered[256, False])
            assert np.array_equal(after, rendered[256, True])
            changed = np.flatnonzero(np.any(stock != after, axis=1))
            assert len(changed)
            result["slots"][slot] = {"stock_sha256": hashlib.sha256(stock.tobytes()).hexdigest(),
                                      "sync_changed_frames": len(changed), "first_sync_difference": int(changed[0]),
                                      "same_pcm_128_256": True}
            print(slot, result["slots"][slot], flush=True)

        position, preset = pitch["8.3"]
        ids = {int(i): identifier for i, identifier in preset["parameter_ids"].items()}
        plan = defaults(position, preset)
        start = 2 * 4096
        plan.extend((start, f"label {ids[index]} {labels[expected]}")
                    for index, expected in ((6, 3), (7, 3), (8, 3), (9, 259), (10, 259), (11, 259)))
        edits = ((8, 38), (7, 270), (0, 512), (5, 0), (5, 1), (11, 30))
        for i, (index, word) in enumerate(edits, 1):
            at = i * STEP
            plan.extend(((at, f"set {ids[index]} {word}"), (at + 512, f"get {ids[index]} {word}")))
            if index == 5:
                # The original Sync applies the current pitch direction to
                # both Z80s when switching between Stereo and Dual Mono.
                plan.append((at + 512, "pitch-sync 1"))
        for i, expected in enumerate((intervals[12, 38], glide[270], glide[270]), 1):
            at = i * STEP + 1024
            plan.extend((at, f"label {ids[index]} {labels[expected]}") for index in (6, 7, 8))
            plan.append((at, f"label {ids[11]} {labels[259]}"))
        signal = tone((len(edits) + 1) * STEP)
        series, _ = host_run(out, work / "edit-series", signal, plan, env=environment, block=128)
        freqs = np.array([peak_frequency(series[i + STEP // 2:i + STEP]) for i in range(0, len(series), STEP)])
        print("8.3 frequency sequence", freqs.tolist(), flush=True)
        assert np.allclose(freqs[0], [1011.7, 988.3], atol=0.4)
        # Splice sidebands can move the largest FFT bin during a live change.
        assert np.allclose(freqs[1], [1023.4, 988.3], atol=1.5)
        assert freqs[2, 0] > 1050 and abs(freqs[2, 1] - freqs[1, 1]) < 1.5
        assert np.allclose(freqs[3], freqs[2], atol=1.5)
        assert abs(freqs[4, 0] - freqs[4, 1]) < 0.4
        assert np.allclose(freqs[6], [1023.4, 992.2], atol=0.4)
        same, _ = host_run(out, work / "edit-series-256", signal, plan, env=environment, block=256)
        assert np.array_equal(same, series)
        if intel:
            same, _ = host_run(out, work / "edit-series-x86", signal, plan, env=environment, block=128, architecture="x86_64")
            assert np.array_equal(same, series)
            result["rosetta_edit_series_matches"] = True
        result["8.3_frequency_hz"] = freqs.tolist()
        result["8.3_edits_128_256_match"] = True
        # A local, unnormalised AU render lets the user hear the fine and Glide changes.
        write_wave(out / "pitch-8.3-edit-series.wav", pcm24(series.tolist()))
    (out / "pitch-au-audit.json").write_text(json.dumps(result, indent=2) + "\n")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path, default=CANDIDATE)
    parser.add_argument("--intel", action="store_true")
    args = parser.parse_args()
    verify(args.out.resolve(), args.intel)
