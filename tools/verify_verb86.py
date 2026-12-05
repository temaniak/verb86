"""Compare a full verb86 AU against the audited original in the internal AU host."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import os
from pathlib import Path
import plistlib
import struct
import subprocess
import tempfile

import numpy as np

from build_verb86 import SOURCE, verified_reference


RATE = 48000
BLOCK = 128
PLAY = 73728


def digest(data):
    return hashlib.sha256(data).hexdigest()


def stimulus():
    signal = np.zeros((144000, 2), dtype="<i4")
    signal[8192, 0] = 22000
    signal[20480, 1] = -18000
    angle = 2 * np.pi * np.arange(73728) / RATE
    # Unequal stereo, two dynamics levels, and continued input after Doppler Play.
    for channel, frequency in enumerate((997, 631)):
        tone = np.sin(frequency * angle) + 0.3 * np.sin(77 * angle)
        tone *= np.where(np.arange(len(tone)) < 24000, 1350, 14900)
        signal[32768:32768 + len(tone), channel] = np.rint(tone)
    return signal


def compile_host(reference, out):
    host = out / "verb86-au-host"
    subprocess.run(["clang++", "-std=c++20", "-O2", "-arch", "arm64", "-arch", "x86_64",
                    "-mmacosx-version-min=12.0", "-DLEX480_HALL_SIZE_CONTROL", "-DLEX480_EXTENDED_REVERBS",
                    "-I", SOURCE / "native", "-I", reference, SOURCE / "tools/au_probe_smoke.cpp",
                    "-framework", "AudioToolbox", "-framework", "CoreFoundation", "-o", host], check=True)
    return host


def compare(reference, candidate, rom, out, jobs):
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
    ref_menu = contract(ref_bin)
    if contract(binary) != ref_menu:
        raise ValueError("Program/FactoryPresets or live parameter metadata differs")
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
    signal = stimulus()
    with tempfile.TemporaryDirectory(prefix="verb86-au-ab-") as name:
        work = Path(name)
        selection = work / "rom-source.txt"
        selection.write_text(str(rom))
        env = dict(os.environ, LEX480_ROM_SELECTION_FILE=str(selection))
        fixture = work / "input.bin"
        fixture.write_bytes(struct.pack("<II", len(signal), 0) + signal.tobytes())
        def render(pair):
            i, p = pair
            with tempfile.TemporaryDirectory(dir=work) as folder:
                run = Path(folder)
                plan = run / "plan.txt"
                commands = [f"0 program {i}", "0 init 0", "0 rom-read 2 1", f"0 present {p['number']}"]
                if p["algorithm"] == 0x0b:
                    commands.append(f"{PLAY} doppler-play 1")
                plan.write_text("\n".join(commands) + "\n")
                outputs = []
                routes = []
                for image in (ref_bin, binary):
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
                            host_routes=routes, reference_sha256=digest(original), candidate_sha256=digest(result),
                            byte_identical=match, nonzero_samples=int(np.count_nonzero(samples)),
                            passed=match and len(samples) == 2*len(signal) and bool(samples.any()))
        with ThreadPoolExecutor(max_workers=jobs) as pool:
            programs = []
            for result in pool.map(render, enumerate(catalog)):
                programs.append(result)
                if len(programs) % 24 == 0:
                    print(f"{len(programs)}/{len(catalog)} programs compared", flush=True)
    report = dict(reference=str(ref_bin), candidate=str(binary), reference_sha256=digest(ref_bin.read_bytes()),
                  candidate_sha256=digest(binary.read_bytes()), manufacturer=ident["manufacturer"], subtype=ident["subtype"],
                  architectures=subprocess.check_output(["lipo", "-archs", binary], text=True).split(),
                  host_architecture=os.uname().machine, rate=RATE, block=BLOCK, stimulus_sha256=digest(signal.tobytes()),
                  parameter_contract_sha256=digest(ref_menu.encode()), exposed_parameter_ids=sorted(set.union(*ids.values())),
                  banks=len(banks), algorithms=len(layouts), pages=sum(map(len, layouts.values())), resources_compared=len(paths),
                  catalog_count=len(catalog), passed=sum(p["passed"] for p in programs), programs=programs)
    report_path = out / "full-au-comparison.json"
    report_path.write_text(json.dumps(report, indent=2) + "\n")
    print(f"{report['passed']}/{len(catalog)} passed. {report_path}", flush=True)
    return report["passed"] == len(catalog)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for key in ("reference", "candidate", "rom", "out"):
        parser.add_argument("--" + key, type=Path, required=True)
    parser.add_argument("--jobs", type=int, default=3, choices=range(1, 9))
    args = parser.parse_args()
    raise SystemExit(0 if compare(*(p.resolve() for p in (args.reference, args.candidate, args.rom, args.out)), args.jobs) else 1)
