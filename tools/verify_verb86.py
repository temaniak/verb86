"""Compare a full verb86 AU against the audited original in the internal AU host."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import os
from pathlib import Path
import plistlib
import shutil
import struct
import subprocess
import tempfile

import numpy as np

from build_verb86 import SOURCE, verified_reference


from verb86_fixture import BLOCK, PLAY, RATE, stimulus


def digest(data):
    return hashlib.sha256(data).hexdigest()


def compile_host(reference, out):
    host = out / "verb86-au-host"
    subprocess.run(["clang++", "-std=c++20", "-O2", "-arch", "arm64", "-arch", "x86_64",
                    "-mmacosx-version-min=12.0", "-DLEX480_HALL_SIZE_CONTROL", "-DLEX480_EXTENDED_REVERBS",
                    "-I", SOURCE / "native", "-I", reference, SOURCE / "tools/au_probe_smoke.cpp",
                    "-framework", "AudioToolbox", "-framework", "CoreFoundation", "-o", host], check=True)
    return host


def rom_reference_view(work, ref_bin, stock, overrides):
    """Run the audited ROM engine with original boot states captured with mapped SRAM DMA."""
    contents = work / "rom-reference" / "Contents"
    executable = contents / "MacOS" / ref_bin.name
    executable.parent.mkdir(parents=True)
    shutil.copy2(ref_bin, executable)
    resources = contents / "Resources"
    destinations = resources / "prepared"
    destinations.mkdir(parents=True)
    for path in stock.iterdir():
        if path.name != "prepared":
            (resources / path.name).symlink_to(path.resolve())
    for path in (stock / "prepared").iterdir():
        target = overrides.get(path.name, path)
        if not target.exists():
            raise ValueError(f"Missing corrected ROM state for {path.name}")
        (destinations / path.name).symlink_to(target.resolve())
    return executable


def compare(reference, candidate, rom, out, jobs, prime_prepared=None, frequency_prepared=None):
    ref_contents, _, ref_bin = verified_reference(reference)
    out.mkdir(parents=True, exist_ok=True)
    info = plistlib.loads((candidate / "Contents/Info.plist").read_bytes())
    binary = candidate / "Contents/MacOS" / info["CFBundleExecutable"]
    ident = info["AudioComponents"][0]
    if (info["CFBundleIdentifier"], ident["name"], ident["type"], ident["subtype"], ident["manufacturer"]) != (
            "com.nkstuff.verb86", "NK Stuff: verb86", "aufx", "Vb86", "NkSf"):
        raise ValueError("Unexpected verb86 identity")
    subprocess.run(["codesign", "--verify", "--strict", candidate], check=True)
    catalog = json.loads((reference / "catalog.json").read_text())
    banks = json.loads((reference / "bank-menu.json").read_text())
    layouts = json.loads((reference / "larc-pages.json").read_text())
    stock = ref_contents / "Resources"
    resources = candidate / "Contents/Resources"
    def files(root):
        return {p.relative_to(root) for p in root.rglob("*") if not p.is_dir()}
    paths = files(stock)
    if paths != files(resources):
        raise ValueError("Candidate resource inventory differs from reference")
    for path in paths:
        left, right = stock / path, resources / path
        if left.is_symlink() != right.is_symlink() or (left.is_symlink() and left.readlink() != right.readlink()):
            raise ValueError(f"Different resource link {path}")
        if left.read_bytes() != right.read_bytes():
            raise ValueError(f"Different resource {path}")
    host = compile_host(reference, out)
    def contract(image):
        return subprocess.check_output([host, "--factory-contract", image], text=True)
    # Earlier probe bundles predate the global mix parameter.
    ref_menu = "\n".join(row for row in contract(ref_bin).splitlines()
                         if not row.startswith("parameter\t") or row.split("\t")[2] != "247")
    candidate_menu = contract(binary)
    menus = [s for s in ref_menu.splitlines() if not s.startswith("parameter\t")]
    wanted = [f"Program {len(catalog)}, FactoryPresets {len(catalog)}",
              *(f"{i}\t{p['number']}\t{p['slot']} {p['name']}" for i, p in enumerate(catalog))]
    if menus != wanted:
        raise ValueError("Runtime Program menu differs from audited factory records")
    ids = {i: set() for i in range(len(catalog))}
    for line in ref_menu.splitlines():
        if line.startswith("parameter\t"):
            _, pos, param, _ = line.split("\t", 3)
            ids[int(pos)].add(int(param))
    for i, preset in enumerate(catalog):
        if not (set(preset["parameter_ids"].values()) | {1}) <= ids[i]:
            raise ValueError(f"Missing native fader in {preset['slot']}")
    if sorted(p["program_index"] for b in banks for p in b["programs"]) != list(range(len(catalog))):
        raise ValueError("Bank browser does not cover the factory catalog")
    # Compare each surviving slot at its historical Program index, including its
    # entire per-program parameter contract. Withdrawn indices remain reserved.
    closed = {i: p for i, p in enumerate(catalog) if p["slot"] == "9.2"}
    active = [(i, p) for i, p in enumerate(catalog) if i not in closed]
    expected = [f"Program {len(catalog)}, FactoryPresets {len(active)}"]
    for row in ref_menu.splitlines()[1:]:
        fields = row.split("\t")
        index = int(fields[1] if fields[0] == "parameter" else fields[0])
        if index not in closed:
            expected.append(row)
        elif fields[0] != "parameter":
            expected.append(f"reserved\t{index}\tUnavailable")
    candidate_rows = candidate_menu.splitlines()
    new_parameter = [row for row in candidate_rows if row.startswith("parameter\t") and row.split("\t")[2] == "247"]
    wet_ids_and_names = [row.split("\t", 4)[:4] for row in new_parameter]
    wanted_wet = [["parameter", str(i), "247", "Global Dry/Wet"] for i, _ in active]
    if wet_ids_and_names != wanted_wet or [row for row in candidate_rows if row not in new_parameter] != expected:
        raise ValueError("Candidate factory availability, Program indices or live parameter metadata differs")
    signal = stimulus()
    with tempfile.TemporaryDirectory(prefix="verb86-au-ab-") as name:
        work = Path(name)
        selection = work / "rom-source.txt"
        selection.write_text(str(rom))
        env = dict(os.environ, LEX480_ROM_SELECTION_FILE=str(selection))
        fixture = work / "input.bin"
        fixture.write_bytes(struct.pack("<II", len(signal), 0) + signal.tobytes())
        corrected = {p["slot"]: directory / p["slot"] for p in catalog
                     for directory, families in ((prime_prepared, {0x25}), (frequency_prepared, {0x6a, 0x6b}))
                     if directory and p["algorithm"] in families}
        corrected_bin = rom_reference_view(work, ref_bin, stock, corrected) if corrected else ref_bin
        def render(pair):
            i, p = pair
            with tempfile.TemporaryDirectory(dir=work) as folder:
                run = Path(folder)
                plan = run / "plan.txt"
                commands = [f"0 program {i}", "0 init 0", "0 rom-read 2 1", f"0 present {p['number']}"]
                if p["algorithm"] == 0x0b:
                    commands.append(f"{PLAY} doppler-play 1")
                outputs = []
                routes = []
                program_reference = corrected_bin if p["slot"] in corrected else ref_bin
                for image, raw_reference in ((program_reference, True), (binary, False)):
                    # The plug-in routes Plate's duplicate "ALL EFFECTS" value to
                    # the true wet endpoint; use that endpoint in the raw ROM probe.
                    edits = ["0 set 19 255"] if raw_reference and 31 <= p["number"] <= 35 else []
                    plan.write_text("\n".join(commands + edits) + "\n")
                    pcm = run / "out.pcm"
                    process = subprocess.run([host, "--factory-plan", image, fixture, plan, pcm, run / "time.csv",
                                              str(BLOCK)], env=env, text=True, capture_output=True)
                    if process.returncode:
                        raise RuntimeError(f"{p['slot']} {image.name}: {process.stderr}")
                    outputs.append(pcm.read_bytes())
                    routes.append(process.stdout.splitlines()[-1])
                original, result = outputs
                samples = np.frombuffer(result, dtype="<i4")
                match = original == result
                return dict(slot=p["slot"], name=p["name"], algorithm=p["algorithm"], factory_number=p["number"],
                            program=i, frames=len(samples)//2, factory_parameter_ids=sorted(p["parameter_ids"].values()),
                            eq_gain_id=p["parameter_ids"].get("5") if p["algorithm"] in (0x32, 0x70) else None,
                            host_routes=routes, reference_sha256=digest(original), candidate_sha256=digest(result),
                            byte_identical=match, nonzero_samples=int(np.count_nonzero(samples)),
                            passed=match and len(samples) == 2*len(signal) and bool(samples.any()))
        with ThreadPoolExecutor(max_workers=jobs) as pool:
            programs = []
            for result in pool.map(render, active):
                programs.append(result)
                if len(programs) % 24 == 0:
                    print(f"{len(programs)}/{len(active)} programs compared", flush=True)
    report = dict(reference=str(ref_bin), candidate=str(binary), reference_sha256=digest(ref_bin.read_bytes()),
                  candidate_sha256=digest(binary.read_bytes()), manufacturer=ident["manufacturer"], subtype=ident["subtype"],
                  architectures=subprocess.check_output(["lipo", "-archs", binary], text=True).split(),
                  host_architecture=os.uname().machine, rate=RATE, block=BLOCK, stimulus_sha256=digest(signal.tobytes()),
                  parameter_contract_sha256=digest(candidate_menu.encode()),
                  exposed_parameter_ids=sorted(set.union({247}, *(ids[i] for i, _ in active))),
                  program_positions=len(catalog), reserved_programs={i: p["slot"] for i, p in closed.items()},
                  banks=len(banks), algorithms=len(layouts), pages=sum(map(len, layouts.values())), resources_compared=len(paths),
                  catalog_count=len(active), passed=sum(p["passed"] for p in programs), programs=programs)
    if prime_prepared:
        report["prime_rom_prepared"] = str(prime_prepared)
    if frequency_prepared:
        report["frequency_rom_prepared"] = str(frequency_prepared)
    report_path = out / "full-au-comparison.json"
    report_path.write_text(json.dumps(report, indent=2) + "\n")
    print(f"{report['passed']}/{len(active)} passed. {report_path}", flush=True)
    return report["passed"] == len(active)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for key in ("reference", "candidate", "rom", "out"):
        parser.add_argument("--" + key, type=Path, required=True)
    parser.add_argument("--jobs", type=int, default=3, choices=range(1, 9))
    parser.add_argument("--prime-prepared", type=Path, help="Original ROM Prime Time states prepared with mapped DMA")
    parser.add_argument("--frequency-prepared", type=Path,
                        help="Original ROM Frequency Dynamics and Distression states prepared with mapped DMA")
    args = parser.parse_args()
    prime_prepared = args.prime_prepared.resolve() if args.prime_prepared else None
    frequency_prepared = args.frequency_prepared.resolve() if args.frequency_prepared else None
    raise SystemExit(0 if compare(*(p.resolve() for p in (args.reference, args.candidate, args.rom, args.out)),
                                  args.jobs, prime_prepared, frequency_prepared) else 1)
