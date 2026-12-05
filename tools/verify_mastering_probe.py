"""Verify the local Stereo Adjust and PONS mastering probe in the AU host."""

import argparse
import csv
import hashlib
import json
import os
from pathlib import Path
import tempfile

import numpy as np

from tools.build_factory_reverbs import MASTERING, OUT, ROOT
from tools.verify_builtin_au import EXECUTABLE
from tools.verify_factory_reverbs import host_run

PROBE = OUT / "program-1.13.0-mastering-probe"
RATE = 48000
EDIT = 4096
HITS = (12288, 16384, 20480, 24576)
MODES = {
    0: ((16384, 0), (0, 16384)),
    1: ((16384, 0), (0, -16384)),
    2: ((0, 16384), (16384, 0)),
    3: ((0, 16384), (-16384, 0)),
}


def routing(pcm):
    results = []
    for frame in HITS:
        window = pcm[frame:frame + 32]
        at = np.argmax(np.abs(window), axis=0)
        results.append({"offset": at.tolist(), "pcm": window[at, [0, 1]].tolist()})
    return results


def route_matches(results, expected):
    signed = [tuple(row["pcm"]) for row in results]
    return signed == [*expected, *[tuple(-v for v in sample) for sample in expected]]


def measure_tone(pcm, hz):
    samples = pcm[-RATE:].astype(float)
    return (np.abs(np.fft.rfft(samples, axis=0))[[hz]] * 2 / len(samples))[0]


def verify(out, intel=False):
    catalog = json.loads((out / "catalog.json").read_text())
    slots = {p["slot"]: (position, p) for position, p in enumerate(catalog) if p["algorithm"] in (0x0f, 0x82)}
    assert set(slots) == {"9.2", "9.3", "9.4", "9.5", "9.6"}
    with (MASTERING / "larc-9.2/mastering-level.tsv").open() as stream:
        labels = {(int(row["coarse"]), int(row["fine"])): row["level_display"]
                  for row in csv.DictReader(stream, delimiter="\t")}
    report = {"sample_rate": RATE, "blocks": [128, 256],
              "au_sha256": hashlib.sha256((out / EXECUTABLE).read_bytes()).hexdigest()}
    with tempfile.TemporaryDirectory(prefix="lex480-mastering-") as directory:
        work = Path(directory)
        selection = work / "rom.txt"
        selection.write_text(str(ROOT / "roms/480L-v410.zip"))
        environment = dict(os.environ, LEX480_ROM_SELECTION_FILE=str(selection))

        def render(name, slot, drive, commands=(), block=128, architecture=None):
            position, preset = slots[slot]
            reads = [(0, f"get {identifier} {preset['words'][int(index)]}")
                     for index, identifier in preset["parameter_ids"].items()]
            plan = [(0, f"program {position}"), (0, "init 0"), (0, "rom-read 2 1"),
                    (0, f"present {preset['number']}"), (0, f"count {len(reads) + 22}"), *reads, *commands]
            return host_run(out, work / f"{name}-{slot}-{block}-{architecture}", drive, plan,
                            env=environment, block=block, architecture=architecture)[0]

        impulse = np.zeros((32768, 2), dtype="<i4")
        impulse[list(HITS)] = [[16384, 0], [0, 16384], [-16384, 0], [0, -16384]]
        report["factory_routes"] = {}
        for slot in ("9.2", "9.4", "9.5", "9.6"):
            a, b = [render("stock", slot, impulse, block=block) for block in (128, 256)]
            assert np.array_equal(a, b), slot
            result = routing(a)
            report["factory_routes"][slot] = result
            if slot != "9.4":
                assert route_matches(result, MODES[{"9.2": 0, "9.5": 1, "9.6": 2}[slot]]), (slot, result)

        controls = slots["9.2"][1]["parameter_ids"]
        report["flip_swap"] = {}
        for mode, expected in MODES.items():
            commands = [(EDIT, f"set {controls['15']} {mode}"), (EDIT + 512, f"get {controls['15']} {mode}")]
            a, b = [render(f"flip-{mode}", "9.2", impulse, commands, block) for block in (128, 256)]
            assert np.array_equal(a, b), mode
            result = routing(a)
            match = route_matches(result, expected)
            if mode != 3:
                assert match, (mode, result)
            report["flip_swap"][mode] = {"expected_route": match, "response": result}

        ms = routing(render("ms-input-order", "9.4", impulse, [(EDIT, f"set {controls['15']} 2")]))
        stereo = report["factory_routes"]["9.4"]
        assert stereo[0]["pcm"][0] * stereo[0]["pcm"][1] < 0 and stereo[1]["pcm"][0] * stereo[1]["pcm"][1] > 0
        assert ms[0]["pcm"] == stereo[1]["pcm"] and ms[1]["pcm"] == stereo[0]["pcm"]
        report["ms_channel_order"] = {"factory_mid": "R", "flip_swap_2_mid": "L", "response_after_switch": ms}

        frames = 65536
        time = np.arange(frames) / RATE
        mono = np.rint(12000 * np.sin(2 * np.pi * 997 * time)).astype("<i4")
        tone = np.column_stack((mono, mono))
        commands = [(EDIT, f"set {controls['0']} 176"), (EDIT + 512, f"label {controls['1']} {labels[176, 15]}"),
                    (2 * EDIT, f"set {controls['1']} 20"), (2 * EDIT + 512, f"label {controls['0']} {labels[176, 20]}")]
        a = render("level-pair", "9.2", tone, commands, 128)
        b = render("level-pair", "9.2", tone, commands, 256)
        assert np.array_equal(a, b)
        if intel:
            c = render("level-pair", "9.2", tone, commands, 128, "x86_64")
            assert np.array_equal(a, c)
            report["rosetta_level_pcm_matches"] = True
        report["level_pair"] = {"display": labels[176, 20],
                                "measured_db": (20*np.log10(measure_tone(a, 997)/measure_tone(tone, 997))).round(3).tolist()}

        # These three controls live outside the factory record. Exercise the
        # actual writes using the usual AU parameter entry point.
        commands = [(EDIT, f"set {controls['19']} 5"), (2 * EDIT, f"set {controls['20']} 2"),
                    (3 * EDIT, f"set {controls['18']} 1"),
                    (3 * EDIT + 512, f"get {controls['18']} 1"),
                    (3 * EDIT + 512, f"get {controls['19']} 5"),
                    (3 * EDIT + 512, f"get {controls['20']} 2")]
        a, b = [render("live-words", "9.2", tone, commands, block) for block in (128, 256)]
        assert np.array_equal(a, b)
        report["extra_larc_words_read_back"] = [18, 19, 20]

        dc = np.tile(np.array([[2048, -1024]], dtype="<i4"), (65536, 1))
        dc_commands = [(EDIT, f"set {controls['18']} 1"), (EDIT * 2, f"set {controls['16']} 140"),
                       (EDIT * 4, f"set {controls['17']} 80"), (EDIT * 8, f"set {controls['18']} 0")]
        a = render("dc-manual", "9.2", dc, dc_commands)
        assert np.array_equal(a, render("dc-manual", "9.2", dc, dc_commands, 256))
        report["dc_manual_and_reset"] = {
            name: a[frame:frame + EDIT // 2].mean(axis=0).tolist()
            for name, frame in (("input", EDIT // 2), ("left", EDIT * 3), ("both", EDIT * 7), ("reset", EDIT * 12))
        }
        assert report["dc_manual_and_reset"] == {
            "input": [2048, -1024], "left": [2886, -1024], "both": [2886, -1416], "reset": [2048, -1024],
        }

        pons = slots["9.3"][1]["parameter_ids"]
        words = slots["9.3"][1]["words"]
        changed = {int(index): words[int(index)] for index in pons}
        edits = {0: 179, 1: 20, 2: 33, 3: 33, 4: 33, 5: 33, 6: 33, 7: 13,
                 8: 25, 9: 84, 10: 171, 11: 1, 12: 72, 13: 0, 14: 5, 15: 2}
        pons_plan = []
        for n, (index, word) in enumerate(edits.items(), 1):
            at = n * EDIT
            pons_plan.extend(((at, f"set {pons[str(index)]} {word}"),
                              (at + 512, f"get {pons[str(index)]} {word}")))
            changed[index] = word
        end = (len(edits) + 1) * EDIT
        pons_plan.extend((end, f"get {pons[str(index)]} {word}") for index, word in changed.items())
        drive = np.tile(tone, (2, 1))
        a, b = [render("pons-live-controls", "9.3", drive, pons_plan, block) for block in (128, 256)]
        assert np.array_equal(a, b)
        report["pons_live_words_read_back"] = list(edits)
        report["pons_flip_swap"] = {}
        for mode, expected in MODES.items():
            commands = [(EDIT, f"set {pons['12']} 0"), (EDIT + 256, f"set {pons['13']} 0"),
                        (2 * EDIT, f"set {pons['11']} {mode}")]
            a, b = [render(f"pons-flip-{mode}", "9.3", impulse, commands, block) for block in (128, 256)]
            assert np.array_equal(a, b), mode
            result = routing(a)
            assert route_matches(result, expected), (mode, result)
            report["pons_flip_swap"][mode] = result
        reports = {}
        for name, commands in (("factory", []), ("no_dither", [(EDIT, f"set {pons['12']} 0")]),
                               ("no_pons", [(EDIT, f"set {pons['13']} 0")])):
            a, b = [render(name, "9.3", tone, commands, block) for block in (128, 256)]
            assert np.array_equal(a, b), name
            samples = a[-RATE:]
            quiet = render(f"{name}-quiet", "9.3", np.zeros_like(tone), commands)[-RATE:]
            reports[name] = {"tone_db": (20*np.log10(measure_tone(a, 997)/measure_tone(tone, 997))).round(3).tolist(),
                             "silence_rms_codes": quiet.std(axis=0).round(3).tolist(),
                             "nonzero_lsb_samples": np.count_nonzero(samples & 3, axis=0).tolist(),
                             "sha256": hashlib.sha256(a.tobytes()).hexdigest()}
        assert all(m["nonzero_lsb_samples"] == [0, 0] for m in reports.values())
        assert len({m["sha256"] for m in reports.values()}) == len(reports)
        assert all(np.linalg.norm(reports[name]["silence_rms_codes"]) < np.linalg.norm(reports["factory"]["silence_rms_codes"])
                   for name in ("no_dither", "no_pons"))
        report["pons"] = reports

    (out / "mastering-probe-audit.json").write_text(json.dumps(report, indent=2) + "\n")
    print(json.dumps(report, indent=2))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path, default=PROBE)
    parser.add_argument("--intel", action="store_true")
    args = parser.parse_args()
    verify(args.out.resolve(), args.intel)
