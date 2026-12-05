"""Verify factory programs on the live controller and record each first blocker."""

import argparse
from collections import defaultdict
import csv
from hashlib import sha256
import json
from math import sqrt
from pathlib import Path

from src.factory_smoke import board_gap, probes
from src.native_controller import render
from tools.prepare_native_controller import prepare
from tools.verify_live_engine import compare_run


EDIT_FRAME = 2048
IMPULSE_FRAME = 8192
FRAMES = 64_000
SAMPLE_RATE = 48_000
PREFERRED = {2: "1.1", 3: "6.2"}


def choose_programs(catalog, coverage, slots, all_descriptors):
    entries = {p["slot"]: p for p in coverage["programs"]}
    algorithms = {a["id"]: a for a in catalog["algorithms"]}
    grouped = defaultdict(list)
    for program in catalog["programs"]:
        if board_gap(program, algorithms[program["algorithm"]]) is None:
            grouped[program["algorithm"]].append(program)
    if slots:
        eligible = {p["slot"]: p for group in grouped.values() for p in group}
        try:
            return [eligible[slot] for slot in slots]
        except KeyError as error:
            raise ValueError(f"{error.args[0]} requires hardware absent from the live fixture") from error
    result, other = [], []
    for algorithm, group in grouped.items():
        viable = [p for p in group if entries[p["slot"]].get("input_sensitive")]
        if viable:
            result.append(next((p for p in viable if p["slot"] == PREFERRED.get(algorithm)), viable[0]))
        elif all_descriptors:
            other.append(group[0])
    return result + other


def test_inputs(frames):
    silence = ((0, 0),) * frames
    left = silence[:IMPULSE_FRAME] + ((0x8000, 0),) + silence[IMPULSE_FRAME + 1:]
    right = silence[:IMPULSE_FRAME] + ((0, 0x8000),) + silence[IMPULSE_FRAME + 1:]
    return silence, left, right


def get_prepared(folder, preset, frames, edits, bounded_startup):
    prepare(preset, folder, frames, edits, bounded_startup=bounded_startup)
    return folder / "report.json"


def describe_preparation_error(error, folder):
    log = folder / "ghidra-console.log"
    if "exited before" in str(error) and log.is_file():
        causes = [line.strip() for line in log.read_text().splitlines() if
                  line.startswith(("ERROR REPORT SCRIPT ERROR", "Caused by:"))]
        if causes:
            return causes[-1].removeprefix("ERROR REPORT SCRIPT ERROR:  (HeadlessAnalyzer) ").removeprefix("Caused by: ")
    return str(error)


def edits_finished(output, edits):
    expected = [(index, value) for _, index, value in edits]
    with (output / "live-bus.csv").open(newline="") as file:
        done = [(int(row["address"], 16), int(row["bytes"], 16)) for row in csv.DictReader(file)
                if row["kind"] == "parameter_done"]
    return done == expected


def onset_metrics(report):
    window = SAMPLE_RATE // 10
    channels = {}
    for ch, values in report["channels"].items():
        first = values["first_nonzero"]
        full_windows = report["frames"] // window
        ac_rms = [sqrt(max(0, energy / window - mean**2)) for energy, mean in
                  zip(values["energy_per_100ms"][:full_windows], values["mean_per_100ms"][:full_windows])]
        channels[ch] = {"first_nonzero_relative_to_impulse": first - IMPULSE_FRAME if first is not None else None,
                        "peak": values["peak"], "clipped": values["clipped"],
                        "peak_ac_rms_100ms": max(ac_rms), "last_full_ac_rms_100ms": ac_rms[-1],
                        "last_full_mean_100ms": values["mean_per_100ms"][full_windows - 1]}
    return channels


def run_program(program, edit, output, frames, library, *, bounded_startup=False):
    preset = program["slot"]
    result = {"slot": preset, "name": program["name"], "algorithm": program["algorithm"],
              "preparation": "unattempted", "stock": "unattempted", "parameter": "unavailable"}
    edits = ((EDIT_FRAME, *edit),) if edit[0] >= 0 else ()
    try:
        manifest = get_prepared(output / "prepare", preset, frames, edits, bounded_startup)
        result["preparation"] = "passed"
    except (RuntimeError, OSError, ValueError) as error:
        if not edits:
            result.update(preparation="blocked", preparation_error=describe_preparation_error(error, output / "prepare"))
            return result
        result.update(parameter="preparation-blocked", parameter_error=describe_preparation_error(error, output / "prepare"))
        try:
            manifest = get_prepared(output / "prepare-stock", preset, frames, (), bounded_startup)
            result["preparation"] = "stock-only"
        except (RuntimeError, OSError, ValueError) as error:
            result.update(preparation="blocked",
                          preparation_error=describe_preparation_error(error, output / "prepare-stock"))
            return result

    result["preparation_manifest"] = str(manifest)
    silence, left, right = test_inputs(frames)
    captured = {}
    for name, samples, size in (("silence", silence, 128), ("left", left, 128), ("right", right, 128),
                                ("left-repeat", left, 257)):
        try:
            captured[name] = render(manifest, samples, output / name, block_size=size, profile=False, library=library)
        except (RuntimeError, ValueError, OSError) as error:
            result.update(stock="blocked", first_failed_stimulus=name, stock_error=str(error))
            return result
    try:
        compare_run(output / "left-repeat", output / "left")
    except SystemExit as error:
        result.update(stock="reblocking-differs", stock_error=str(error))
        return result

    zero = captured["silence"]["pcm_sha256"]
    result.update(stock="rendered", repeatable=True,
                  silent=all(v["peak"] == 0 for v in captured["silence"]["channels"].values()),
                  input_sensitive={name: captured[name]["pcm_sha256"] != zero for name in ("left", "right")},
                  pcm_sha256={name: capture["pcm_sha256"] for name, capture in captured.items()},
                  active_wcs_writes={name: captured[name]["active_wcs_writes"] for name in ("silence", "left", "right")},
                  channels={name: onset_metrics(captured[name]) for name in ("silence", "left", "right")})

    if edits and result["preparation"] == "passed":
        result["edit"] = list(edits[0])
        try:
            changed = render(manifest, left, output / "edited", edits=edits, block_size=257, profile=False, library=library)
            if edits_finished(output / "edited", edits):
                result["parameter"] = "pcm-changed" if changed["pcm_sha256"] != captured["left"]["pcm_sha256"] else "pcm-equal"
                result["pcm_sha256"]["edited"] = changed["pcm_sha256"]
                result["edited_wcs_writes"] = changed["active_wcs_writes"]
                result["edited_channels"] = onset_metrics(changed)
                render(manifest, left, output / "edited-repeat", edits=edits, block_size=128, profile=False, library=library)
                compare_run(output / "edited-repeat", output / "edited")
                result["edited_repeatable"] = True
            else:
                result["parameter"] = "incomplete"
        except SystemExit as error:
            result.update(parameter="reblocking-differs", parameter_error=str(error))
        except (RuntimeError, ValueError, OSError) as error:
            result.update(parameter="blocked", parameter_error=str(error))
    return result


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("--library", type=Path, required=True)
    parser.add_argument("--catalog", type=Path, default=Path("analysis/local/catalog-v410/catalog.json"))
    parser.add_argument("--coverage", type=Path, default=Path("analysis/local/catalog-v410/coverage-final.json"))
    parser.add_argument("--slot", action="append")
    parser.add_argument("--edit", nargs=3, action="append", metavar=("SLOT", "WORD", "VALUE"), default=[],
                        help="Override the factory-derived edit for this slot")
    parser.add_argument("--all-descriptors", action="store_true")
    parser.add_argument("--bounded-startup", action="store_true")
    parser.add_argument("--frames", type=int, default=FRAMES)
    args = parser.parse_args(argv)
    if args.frames <= IMPULSE_FRAME:
        parser.error("Use an audio window containing the impulse")
    catalog, coverage = (json.loads(path.read_text()) for path in (args.catalog, args.coverage))
    selected = choose_programs(catalog, coverage, args.slot, args.all_descriptors)
    if not selected:
        parser.error("No programs are eligible")
    records = {p["slot"]: p for p in selected}
    edits = {slot: (index, word) for slot, _, index, word in probes(catalog)}
    for slot, index_text, word_text in args.edit:
        try:
            index, word = int(index_text, 0), int(word_text, 0)
            if not 0 <= index < records[slot]["parameters"] or not 0 <= word <= 0xffff:
                raise ValueError(f"{slot} edit must use a preset word and a 16-bit value")
        except KeyError:
            parser.error(f"{slot} is outside the selected slots")
        except ValueError as error:
            parser.error(str(error))
        edits[slot] = index, word
    args.output.mkdir(parents=True, exist_ok=True)
    binary = sha256(args.library.read_bytes()).hexdigest()
    results = []
    for program in selected:
        slot = program["slot"]
        row = run_program(program, edits.get(slot, (-1, 0)), args.output / slot, args.frames, args.library,
                          bounded_startup=args.bounded_startup)
        results.append(row)
        report = {"experimental": True, "sample_rate": SAMPLE_RATE, "frames": args.frames,
                  "impulse_frame": IMPULSE_FRAME, "impulse_code": 0x8000, "block_sizes": [128, 257],
                  "selected": [p["slot"] for p in selected], "bounded_startup": args.bounded_startup,
                  "library": str(args.library),
                  "binary_sha256": binary, "programs": results}
        (args.output / "report.json").write_text(json.dumps(report, indent=2) + "\n")
        print(f"{slot} {row['name']}: {row['preparation']}, {row['stock']}, {row['parameter']}", flush=True)


if __name__ == "__main__":
    main()
