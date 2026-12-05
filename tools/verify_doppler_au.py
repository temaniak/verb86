"""Verify original Doppler PLAY, motion controls and level trigger through the AU."""

import argparse
import csv
import hashlib
import json
import os
from pathlib import Path
import tempfile

import numpy as np

from src.experimental_render import pcm24, write_wave
from tools.build_factory_reverbs import CANDIDATE, DOPPLER, ROOT
from tools.verify_builtin_au import DOPPLER_PLAY, EXECUTABLE
from tools.verify_factory_reverbs import host_run
from tools.verify_pitch_au import peak_frequency

RATE = 48000
EDIT = 4096
RISE = 143360
SECOND_PLAY = DOPPLER_PLAY + 196608


def signal(frames, level):
    phase = 2 * np.pi * 1000 / RATE * np.arange(frames)
    mono = np.rint(level * np.sin(phase)).astype("<i4")
    return np.column_stack((mono, mono))


def active_span(pcm, minimum=4):
    active = np.flatnonzero(np.max(np.abs(pcm), axis=1) > minimum)
    return [int(active[0]), int(active[-1])] if len(active) else None


def readouts():
    with (DOPPLER / "doppler-time.tsv").open() as stream:
        times = {(int(row["speed"]), int(row["word"])): row["display"]
                 for row in csv.DictReader(stream, delimiter="\t")}
    with (DOPPLER / "doppler-distance.tsv").open() as stream:
        distances = {(times[int(row["speed"]), int(row["time"])], int(row["word"])): row["display"]
                     for row in csv.DictReader(stream, delimiter="\t")}
    return times, distances


def verify(out, intel=False):
    catalog = json.loads((out / "catalog.json").read_text())
    slots = {p["slot"]: (position, p) for position, p in enumerate(catalog) if p["algorithm"] == 0x0b}
    assert set(slots) == {"8.7", "8.8", "8.9", "8.0"}
    pages = json.loads((out / "larc-pages.json").read_text())["11"]
    assert len(pages) == 2 and all(page[0]["action"] == "doppler-play" for page in pages)
    times, distances = readouts()
    report = {"au_sha256": hashlib.sha256((out / EXECUTABLE).read_bytes()).hexdigest(),
              "sample_rate": RATE, "stock": {}, "edits": {}}
    with tempfile.TemporaryDirectory(prefix="lex480-doppler-") as directory:
        work = Path(directory)
        selection = work / "rom.txt"
        selection.write_text(str(ROOT / "roms/480L-v410.zip"))
        environment = dict(os.environ, LEX480_ROM_SELECTION_FILE=str(selection))

        def render(name, slot, drive, commands, block, architecture=None):
            position, preset = slots[slot]
            plan = [(0, f"program {position}"), (0, "init 0"), (0, "rom-read 2 1"),
                    (0, f"present {preset['number']}"), (0, "count 28"), *commands]
            return host_run(out, work / f"{name}-{slot}-{block}-{architecture}", drive, plan,
                            env=environment, block=block, architecture=architecture)[0]

        play = (DOPPLER_PLAY, "doppler-play 1")
        for slot, (_, preset) in slots.items():
            lengths = times[tuple(preset["words"][:2])].split()[0]
            # Allow the original preload, twice TIME, and one second of silence.
            frames = DOPPLER_PLAY + int((3 * float(lengths) + 1) * RATE)
            drive = signal(frames, 12000)
            commands = [(0, f"tail-at-least {int(2 * float(lengths) + 1.3)}"), play]
            a, b = [render("stock", slot, drive, commands, block) for block in (128, 256)]
            span = active_span(a)
            assert span and span[0] > DOPPLER_PLAY and span[1] < frames - RATE // 4, (slot, span)
            assert not np.any(a[:DOPPLER_PLAY]) and np.array_equal(a, b), slot
            report["stock"][slot] = {"span_frames": span, "pcm_sha256": hashlib.sha256(a.tobytes()).hexdigest()}
            if slot == "8.8":
                stock = a
                demo = a[DOPPLER_PLAY - RATE // 4:]

        _, preset = slots["8.8"]
        ids = {int(index): identifier for index, identifier in preset["parameter_ids"].items()}
        speed, time, distance = preset["words"][:3]
        for name, index, word in (("speed_zero", 0, 0), ("time", 1, 10), ("distance", 2, 48),
                                  ("fudge_factor", 3, 64), ("normal", 4, 0)):
            changed = preset["words"].copy()
            changed[index] = word
            time_label = times[tuple(changed[:2])]
            labels = [(EDIT + 512, f"label {ids[1]} {time_label}"),
                      (EDIT + 512, f"label {ids[2]} {distances[time_label, changed[2]]}")]
            if index != 2:
                # Exercise the factory distance caption before an edited TIME or SPEED.
                labels.append((0, f"label {ids[2]} {distances[times[speed, time], distance]}"))
            commands = [(EDIT, f"set {ids[index]} {word}"), (EDIT + 512, f"get {ids[index]} {word}"), *labels, play]
            drive = signal(360448, 12000)
            a, b = [render(name, "8.8", drive, commands, block) for block in (128, 256)]
            span = active_span(a)
            assert span and not np.any(a[:DOPPLER_PLAY]) and np.array_equal(a, b), name
            overlap = min(len(a), len(stock))
            assert not np.array_equal(stock[:overlap], a[:overlap]), name
            report["edits"][name] = {"span_frames": span, "time_display": time_label,
                                     "distance_display": distances[time_label, changed[2]]}
            if name == "speed_zero":
                zero = a
            if name == "time":
                original_span = report["stock"]["8.8"]["span_frames"]
                assert span[1] - span[0] > original_span[1] - original_span[0] + RATE
        windows = (slice(86016, 90112), slice(180224, 184320))
        zoom_hz = [peak_frequency(stock[window]) for window in windows]
        zero_hz = [peak_frequency(zero[window]) for window in windows]
        assert zoom_hz[0][0] > 1250 and zoom_hz[1][0] < 850, zoom_hz
        # ROM 06c58c–06c590 sends one to the DSP when the slider is zero.
        commands = [(EDIT, f"set {ids[0]} 1"), (EDIT + 512, f"label {ids[0]} 4 KMPH"), play]
        minimum = render("minimum_speed", "8.8", signal(len(zero), 12000), commands, 128)
        assert np.array_equal(minimum, zero) and np.allclose(zero_hz, 1000, atol=6), zero_hz
        report["zoom_hz"] = zoom_hz
        report["speed_zero_hz"] = zero_hz
        report["speed_positions_0_and_1_pcm_match"] = True

        n = 425984
        drive = signal(n, 12000)
        commands = [play, (SECOND_PLAY, "doppler-play 1")]
        a, b = [render("manual-repeat", "8.8", drive, commands, block) for block in (128, 256)]
        assert np.array_equal(a, b) and np.array_equal(a[:SECOND_PLAY], stock[:SECOND_PLAY])
        report["manual_repeat_span_frames"] = active_span(a[SECOND_PLAY:])
        assert report["manual_repeat_span_frames"]
        if intel:
            c = render("manual-repeat", "8.8", drive, commands, 128, "x86_64")
            assert np.array_equal(a, c)
            report["rosetta_repeat_pcm_matches"] = True

        leave, recall = 6144, 36864
        commands = [(leave, "preset 1"), (recall, f"preset {preset['number']}"),
                    (recall + 512, f"get {ids[0]} {speed}"), (recall + DOPPLER_PLAY, "doppler-play 1")]
        a = render("recall", "8.8", signal(recall + len(stock), 12000), commands, 128)
        assert np.any(a[leave:recall]) and np.array_equal(a[recall:], stock)
        report["recall_pcm_matches"] = True

        threshold = [(EDIT, f"set {ids[5]} 6"), (EDIT + 512, f"label {ids[5]} LEVEL - 6 DB")]
        drive = signal(n, np.where(np.arange(n) < RISE, 64, 100000))
        a, b = [render("threshold", "8.8", drive, [*threshold, play], block) for block in (128, 256)]
        assert np.array_equal(a, b) and not np.any(a[:RISE])
        span = active_span(a, minimum=64)
        assert span and span[0] > RISE and span[1] < n - RATE, span
        post_pass_peak = np.max(np.abs(a[span[1] + RATE // 4:]), axis=0).tolist()
        assert max(post_pass_peak) <= 32, post_pass_peak
        assert not np.any(render("unarmed", "8.8", drive, threshold, 128))
        assert not np.any(render("below-level", "8.8", signal(n, 64), [*threshold, play], 128))

        second_rise = 368640
        at = np.arange(589824)
        above = ((at >= RISE) & (at < RISE + 49152)) | (at >= second_rise)
        drive = signal(len(at), np.where(above, 100000, 64))
        arm = (second_rise - 8192, "doppler-play 1")
        idle = render("second-rise-unarmed", "8.8", drive, [*threshold, play], 128)
        rearmed = render("second-rise-rearmed", "8.8", drive, [*threshold, play, arm], 128)
        assert np.array_equal(idle[:arm[0]], rearmed[:arm[0]])
        assert np.max(np.abs(idle[second_rise:])) <= 32
        second_span = active_span(rearmed[second_rise:], minimum=64)
        assert second_span and second_span[0] > 0 and np.abs(rearmed[second_rise:]).max() > 90000
        report["trigger"] = {"threshold_display": "LEVEL - 6 DB", "rise_frame": RISE, "span_frames": span,
                             "below_level_silent": True, "unarmed_silent": True, "one_pass_per_arm": True,
                             "post_pass_peak_codes": post_pass_peak,
                             "post_pass_peak_dbfs": round(20 * np.log10(max(post_pass_peak) / 131072), 1),
                             "second_rise_frame": second_rise, "rearmed_span_after_second_rise_frames": second_span}

    report["same_pcm_128_256"] = True
    (out / "doppler-au-audit.json").write_text(json.dumps(report, indent=2) + "\n")
    write_wave(out / "doppler-8.8-indy-corner.wav", pcm24(demo.tolist()))
    print(json.dumps(report, indent=2))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path, default=CANDIDATE)
    parser.add_argument("--intel", action="store_true")
    args = parser.parse_args()
    verify(args.out.resolve(), args.intel)
