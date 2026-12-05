"""Prepare native factory probes and report separate load, WCS, PCM and parameter evidence."""

import argparse
from collections import Counter, defaultdict
from concurrent.futures import ProcessPoolExecutor
import csv
from functools import lru_cache
from itertools import repeat
from hashlib import sha256
import json
from pathlib import Path
import re

from .catalog import ROOT, Rom, load_catalog
from .experimental_prom import build_proms
from .experimental_render import compile_board, describe_pcm, pcm24, render_pcm
from .hsp import decode_wcs
from .prom_analysis import diagnostic_programs

FRAMES = 8192
IMPULSE = (0x8000, 0x4000)
KNOWN_PROBES = {"1.1": (4, 24), "6.2": (6, 0x159)}


def board_gap(program, algorithm):
    if algorithm["source"] == "classic-cart":
        return "Classic Cart algorithm descriptor and code are absent from this ROM set"
    if program["sme"]:
        return "Factory documentation requires the Sampling Memory Expander"
    if len(algorithm["hsp_blocks"]) > 2:
        return f"Descriptor requires {len(algorithm['hsp_blocks'])} processors, available fixture has two"
    return None


def probes(catalog, four_cores=False):
    rom = Rom(ROOT / "roms" / "host-68008-v410.bin")
    algorithms = {record["id"]: record for record in catalog["algorithms"]}
    groups = defaultdict(list)
    for program in catalog["programs"]:
        address = program["address"] + 16
        words = tuple(rom.integer(address + 2 * i) for i in range(program["parameters"]))
        groups[program["algorithm"]].append((program["slot"], words))
    for program in catalog["programs"]:
        name, identifier = program["slot"], program["algorithm"]
        algorithm = algorithms[identifier]
        cores = len(algorithm["hsp_blocks"])
        expanded = four_cores and algorithm["source"] == "host-rom" and not program["sme"] and cores == 4
        if board_gap(program, algorithm) and not expanded:
            continue
        variants = dict(groups[identifier])
        if name in KNOWN_PROBES:
            yield name, identifier, *KNOWN_PROBES[name]
            continue
        choice = next(((i, value) for w in variants.values() for i, (old, value) in
                       enumerate(zip(variants[name], w)) if old != value), (-1, 0))
        yield (name, identifier, *choice, 4) if expanded else (name, identifier, *choice)


def write_plan(catalog, path, four_cores=False):
    first, rest, ids = [], [], set()
    for row in probes(catalog, four_cores):
        (rest if row[1] in ids else first).append(row)
        ids.add(row[1])
    with path.open("w") as output:
        output.write("# slot algorithm param-index value" + (" [cores]" if four_cores else "") + "\n")
        for row in first + rest:
            output.write(" ".join(map(str, row)) + "\n")


def render_pair(directory, suffix, diagnostics, frames):
    raw = tuple((directory / f"hsp{slave}-{suffix}.wcs").read_bytes() for slave in range(2))
    programs = tuple(map(decode_wcs, raw))
    tables = build_proms(diagnostics, extension_programs=programs)
    compiled = compile_board(programs, tables)
    return render_pcm(compiled, IMPULSE, frames), compiled


@lru_cache(maxsize=1)
def load_diagnostics():
    return diagnostic_programs(ROOT / "roms" / "480L-v410.zip")


def assess_audio(entry, frames=FRAMES):
    path = Path(entry["capture"])
    entry["wcs_sha256"] = [sha256((path / f"hsp{i}-stock.wcs").read_bytes()).hexdigest()
                           for i in range(entry["wcs_pages"])]
    if entry["wcs_pages"] != 2:
        entry.update(pcm="needs-multiboard-wet", pcm_gap="HSP renderer currently maps one board's WET channels")
        return entry
    diagnostics = load_diagnostics()
    entry["pcm_frames"] = frames
    try:
        stock, compiled = render_pair(path, "stock", diagnostics, frames)
        silence = render_pcm(compiled, (0, 0), frames)
        channels = describe_pcm(stock)
        has_signal = any(left or right for left, right in stock)
        clips = sum(values["clipped"] for values in channels.values())
        entry["pcm"] = "clipped" if clips else "nonzero" if has_signal else "zero-window"
        entry["silence_nonzero"] = any(left or right for left, right in silence)
        entry["input_sensitive"] = stock != silence
        entry["pcm_sha256"] = sha256(pcm24(stock)).hexdigest()
        entry["peaks"] = [values["peak"] for values in channels.values()]
        entry["first_nonzero"] = [values["first_nonzero"] for values in channels.values()]
        if entry["parameter"] == "wcs-equal":
            entry["changed_pcm_frames"] = 0
        elif entry["parameter"] == "wcs-changed":
            try:
                edited, _ = render_pair(path, "edited", diagnostics, frames)
                entry["changed_pcm_frames"] = sum(a != b for a, b in zip(stock, edited))
            except (ValueError, RuntimeError) as error:
                entry["parameter_pcm_gap"] = str(error)
    except (ValueError, RuntimeError) as error:
        entry.update(pcm="blocked", pcm_gap=str(error))
    return entry


def assess(catalog, directories, jobs, previous=None):
    attempts = defaultdict(list)
    for directory in directories:
        with (directory / "native.tsv").open(newline="") as records:
            for record in csv.DictReader(records, delimiter="\t"):
                attempts[record["program"]].append((directory, record))
    algorithms = {record["id"]: record for record in catalog["algorithms"]}
    results = []
    for program in catalog["programs"]:
        slot = program["slot"]
        entry = {**program, "native": "unattempted", "pcm": "unattempted", "parameter": "unattempted"}
        blocked = board_gap(program, algorithms[program["algorithm"]])
        if blocked and slot not in attempts:
            entry.update(native="needs-hardware-or-ROM", gap=blocked)
        elif slot in attempts:
            selected = max(reversed(attempts[slot]), key=lambda item: (
                item[1]["load"] == "active-wcs", item[1]["param"] in ("wcs-equal", "wcs-changed"),
            ))
            directory, native = selected
            native = dict(native)
            native["detail"] = re.sub(r"@[a-f0-9]+", "", native["detail"])
            path = directory / slot
            entry.update(native=native["load"], parameter=native["param"], native_detail=native["detail"],
                         capture=str(path), wcs_pages=len(tuple(path.glob("hsp*-stock.wcs"))))
        results.append(entry)

    measured = {}
    previous_rows = {entry["slot"]: entry for entry in previous["programs"]} if previous else {}
    loaded = []
    for entry in results:
        if entry["native"] != "active-wcs":
            continue
        old = previous_rows.get(entry["slot"])
        if old is not None and all(old.get(key) == entry.get(key) for key in ("capture", "native", "parameter")):
            measured[entry["slot"]] = {**entry, **old, "wcs_pages": entry["wcs_pages"]}
        else:
            loaded.append(entry)
    with ProcessPoolExecutor(max_workers=jobs) as workers:
        measured.update((entry["slot"], entry) for entry in workers.map(assess_audio, loaded))
    results = [measured.get(entry["slot"], entry) for entry in results]
    grouped = []
    for algorithm in catalog["algorithms"]:
        selected = [entry for entry in results if entry["algorithm"] == algorithm["id"]]
        grouped.append({"id": algorithm["id"], "source": algorithm["source"],
                        "factory_programs": len(selected), "programs": [entry["slot"] for entry in selected],
                        "native": dict(Counter(entry["native"] for entry in selected)),
                        "pcm": dict(Counter(entry["pcm"] for entry in selected)),
                        "parameter": dict(Counter(entry["parameter"] for entry in selected)),
                        "programs_with_pcm_change": sum(bool(entry.get("changed_pcm_frames")) for entry in selected),
                        "gap": "No factory slot in V4.10" if not selected else None})
    return {"firmware": "4.10", "sample_rate": 48_000, "frames_per_stimulus": FRAMES,
            "stimulus": IMPULSE, "experimental": True, "algorithms": grouped, "programs": results}


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    actions = parser.add_subparsers(dest="action", required=True)
    plan = actions.add_parser("plan")
    plan.add_argument("output", type=Path)
    plan.add_argument("--four-cores", action="store_true", help="Also capture samplers using two HSP boards")
    report = actions.add_parser("report")
    report.add_argument("output", type=Path)
    report.add_argument("captures", nargs="+", type=Path)
    report.add_argument("--jobs", type=int, default=4)
    report.add_argument("--reuse", type=Path, help="Reuse measurements from an earlier report for the same captures")
    late = actions.add_parser("late", help="Recheck initially silent factory programs in a longer window")
    late.add_argument("report", type=Path)
    late.add_argument("output", type=Path)
    late.add_argument("--frames", type=int, default=64_000)
    args = parser.parse_args(argv)
    catalog = load_catalog()
    if args.action == "plan":
        write_plan(catalog, args.output, args.four_cores)
    elif args.action == "late":
        if args.frames <= FRAMES:
            parser.error(f"The late window must exceed {FRAMES} frames")
        report = json.loads(args.report.read_text())
        zeros = [entry for entry in report["programs"] if entry["pcm"] == "zero-window"]
        with ProcessPoolExecutor(max_workers=3) as workers:
            rechecked = list(workers.map(assess_audio, zeros, repeat(args.frames)))
        args.output.write_text(json.dumps({"frames": args.frames, "programs": rechecked}, indent=2) + "\n")
    else:
        previous = json.loads(args.reuse.read_text()) if args.reuse else None
        result = assess(catalog, args.captures, args.jobs, previous)
        args.output.write_text(json.dumps(result, indent=2) + "\n")
        for field in ("native", "pcm", "parameter"):
            print(field, dict(Counter(row[field] for row in result["programs"])))


if __name__ == "__main__":
    main()
