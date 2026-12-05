"""Exercise missing, rejected, imported and remembered ROMs in a detached AU bundle."""

import argparse
import gzip
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

import numpy as np

from tools.build_factory_reverbs import CANDIDATE, PREVIOUS, ROOT, Z80_ROM_RANGES
from tools.verify_factory_reverbs import BLOCK, audio, host_run


def audit(out, firmware, architectures):
    expected_archs = {"arm64", "x86_64"}
    binary = out / "Lexicon480LProbe.component/Contents/MacOS/Lexicon480LProbe"
    actual_archs = set(subprocess.check_output(["/usr/bin/lipo", "-archs", binary], text=True).split())
    if actual_archs != expected_archs:
        raise RuntimeError(f"Expected a universal AU, found {actual_archs}")
    sha = hashlib.sha256(binary.read_bytes()).hexdigest()
    report = {"architectures": sorted(actual_archs), "build_sha256": sha, "renders": {}}
    with tempfile.TemporaryDirectory(prefix="rom-import-", dir=out) as directory:
        work = Path(directory)
        portable = work / "Relocated 480"
        portable.mkdir()
        shutil.copytree(out / "Lexicon480LProbe.component", portable / "Lexicon480LProbe.component", symlinks=True)
        shutil.copy2(out / "au-factory-host", portable / "au-factory-host")
        res = portable / "Lexicon480LProbe.component/Contents/Resources"
        paths = (res / "prepared-paths.txt").read_text().splitlines()
        entries = json.loads((out / "catalog.json").read_text())
        if paths != [preset["runtime_cache"] for preset in entries] or any(Path(path).is_absolute() for path in paths):
            raise RuntimeError("Prepared paths are not portable")
        for path in paths:
            contents = list((res / path).iterdir())
            if not contents or any(not item.resolve().is_relative_to(res) for item in contents):
                raise RuntimeError(f"Resource points outside the bundle: {path}")
            memory = gzip.decompress((res / path / "host.state.gz").read_bytes())[-0x100000:]
            for lo, hi in [(0x20000, 0x30000), (0x60000, 0xc0000)]:
                if any(memory[lo:hi]):
                    raise RuntimeError(f"Raw 68008 ROM remains in {path}")
            for slave in range(2):
                memory = gzip.decompress((res / path / f"z80-{slave}.state.gz").read_bytes())[-0x10000:]
                if any(any(memory[lo:hi]) for lo, hi in Z80_ROM_RANGES):
                    raise RuntimeError(f"Raw Z80 loader remains in {path}")
        report["portable_programs"] = len(paths)

        invalid = work / "invalid ROM.zip"
        invalid.write_bytes(b"not a firmware archive")
        transition = 74 * BLOCK
        source = audio(420 * BLOCK, [9 * BLOCK, 49 * BLOCK, transition + 45 * BLOCK])
        expected_dry = np.vstack((np.zeros((1, 2), dtype=source.dtype), source[:transition-1]))
        reference, _ = host_run(PREVIOUS, work / "reference", source[transition:], [])
        other_programs = {entry["slot"]: entry["number"] for entry in entries
                          if entry["slot"] in ("2.1", "6.2", "11.1", "13.1")}
        references = {}
        for slot, program in other_programs.items():
            references[slot], _ = host_run(PREVIOUS, work / "reference" / slot, source[transition:],
                                            [(0, f"preset {program}")])
        for architecture in architectures:
            folder = work / architecture
            settings = folder / "local ROM selection.txt"
            env = dict(os.environ, LEX480_ROM_SELECTION_FILE=str(settings))
            plan = [(0, "init 0"), (0, "rom-read 0 0"), (24 * BLOCK, f"rom-import 3 {invalid}"),
                    (24 * BLOCK, "rom-read 3 0"), (transition, f"rom-import 2 {firmware}"),
                    (transition, "rom-read 2 1")]
            got, _ = host_run(portable, folder / "import", source, plan, architecture=architecture, env=env)
            if settings.read_text() != str(firmware):
                raise RuntimeError(f"{architecture}: ROM path was not persisted")
            reopened, _ = host_run(portable, folder / "reopened", source[transition:],
                                   [(0, "init 0"), (0, "rom-read 2 1"), (30 * BLOCK, f"rom-import 3 {invalid}"),
                                    (30 * BLOCK, "rom-read 3 1")], architecture=architecture, env=env)
            if settings.read_text() != str(firmware):
                raise RuntimeError(f"{architecture}: invalid ROM replaced the saved path")
            values = {
                "dry_until_import": bool(np.array_equal(got[:transition], expected_dry)),
                "matches_reference_after_import": bool(np.array_equal(got[transition:], reference)),
                "reopens_and_rejects_bad_reload": bool(np.array_equal(reopened, reference)),
                "nonzero_tail": bool(np.any(reopened[50 * BLOCK:])),
            }
            for slot, program in other_programs.items():
                pcm, _ = host_run(portable, folder / slot, source[transition:],
                                  [(0, f"preset {program}"), (0, "init 0"), (0, "rom-read 2 1")],
                                  architecture=architecture, env=env)
                values[f"{slot}_matches_reference"] = bool(np.array_equal(pcm, references[slot]))
            report["renders"][architecture] = values
            print(architecture, values, flush=True)
    (out / "rom-import-audit.json").write_text(json.dumps(report, indent=2) + "\n")
    return all(all(row.values()) for row in report["renders"].values())


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path, default=CANDIDATE)
    parser.add_argument("--rom", type=Path, default=ROOT / "roms/480L-v410.zip")
    parser.add_argument("--arch", nargs="+", default=["arm64", "x86_64"], choices=["arm64", "x86_64"])
    args = parser.parse_args()
    raise SystemExit(0 if audit(args.out.resolve(), args.rom.resolve(), args.arch) else 1)
