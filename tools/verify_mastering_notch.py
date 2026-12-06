r"""Verify factory 9.8 through the internal AU host at 48 kHz.

Run from the repository root with a local 9.8 preparation and factory build.
See the Owner's Manual, Bank 9, pp. 8-7–8-8 for stereo link and
notch controls, and p. 8-11 for the factory 60 Hz, Q=32, -36 dB setup.
Use pipefail so tee preserves the regression exit code.

    set -o pipefail
    work=analysis/local/verb86-mastering-410
    capture=$(cat "$work/final-preparation.txt")
    python3 -m tools.verify_mastering_notch \
      --prepared "$capture/9.8/native-controller" \
      --output "$work/factory-depth.json" 2>&1 | tee "$work/factory-depth.log"
"""

import argparse
import hashlib
import json
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile
from zipfile import ZipFile

import numpy as np

from src.catalog import ROOT, Rom, load_catalog
from tools.build_larc_scales import generate


RATE = 48000
BLOCKS = (128, 256)
WARMUP = 6 * RATE
FRAMES = WARMUP + 2 * RATE
PASSBAND = (40, 50, 70, 1000)
NEARBY = (57, 59, 59.68, 59.92, 60.125, 61, 63)
TARGET_DB = -36
DEPTH_TOLERANCE_DB = 1.5
PASSBAND_TOLERANCE_DB = 1
ROM_HOST_SHA256 = "daa86c10e2549d63a5a7666ef497f6d6aadc949354dafbd94f5a450a92de7c30"
ROM_CHIPS = ((0x20000, 0x10000), (0x60000, 0x20000), (0x80000, 0x20000), (0xA0000, 0x20000))


def fingerprint(data):
    return hashlib.sha256(data).hexdigest()


def build_probe(prepared, assets, work):
    aot = assets / "analysis/local/controller-aot-v410"
    stock = aot / "factory-reverbs-v410/program-1.13.0-mastering-probe/Lexicon480LProbe.component/Contents/Resources"
    generate(aot / "larc-v410/maps", work / "larc-scales.inc",
             size_map=aot / "hall-size-cycle-v410/maps/hall-dependent.tsv")
    contents = work / "NotchProbe.component/Contents"
    binary = contents / "MacOS/NotchProbe"
    binary.parent.mkdir(parents=True)
    resources = contents / "Resources"
    resources.mkdir()
    (resources / "prepared-paths.txt").write_text(f"{prepared}\n{prepared}\n")
    shutil.copyfile(stock / "mastering-experimental-proms.bin", resources / "experimental-proms.bin")
    subprocess.run(["clang++", "-std=c++20", "-O3", "-Wall", "-Wextra", "-Werror",
                    "-DLEX480_HALL_SIZE_CONTROL", "-DLEX480_HALL_RESET_PROBE", "-DLEX480_HALL_PAGE_SEAM",
                    "-DLEX480_PRECOMPILED_HOST", "-DLEX480_PRECOMPILED_Z80",
                    "-I", ROOT / "native", "-I", ROOT / "tools", "-I", work, "-bundle",
                    *(ROOT / "native" / name for name in ("au_probe.cpp", "hsp.cpp", "pcode_cpu.cpp", "live_controller.cpp")),
                    aot / "host-specializations.cpp", aot / "z80-specializations.cpp",
                    "-framework", "AudioToolbox", "-framework", "CoreFoundation", "-o", binary], check=True)
    subprocess.run(["codesign", "--force", "--sign", "-", binary], check=True)
    return binary


def preset_identity(binary, assets):
    resources = binary.parent.parent / "Resources"
    first = (resources / "prepared-paths.txt").read_text().splitlines()[0]
    prepared = resources / first
    record = (prepared / "board.state").read_bytes()[12:]
    host_memory = (prepared / "host.state").read_bytes()[-0x100000:]
    image = assets / "roms/host-68008-v410.bin"
    rom = Rom(image)
    if fingerprint(rom.data) != ROM_HOST_SHA256:
        raise ValueError("The host image differs from the original 480L ROM 4.10")
    factory = next(p for p in load_catalog(image)["programs"] if p["slot"] == "9.8")
    if record != rom.read(factory["address"], 16 + 2 * factory["parameters"]):
        raise ValueError("The probe's initial board does not contain the ROM 4.10 factory record for 9.8")
    words = record[16:]
    if host_memory[0xBE70:0xBE72] != record[:2] or host_memory[0xBBA2:0xBBA2 + len(words)] != words:
        raise ValueError("The live guest bank differs from the factory record")
    if host_memory[0xC1FE:0xC200] != b"\x00\x01":
        raise ValueError("The prepared guest is not configured for 48 kHz")
    archive = assets / "roms/480L-v410.zip"
    with ZipFile(archive) as chips:
        for index, (address, size) in enumerate(ROM_CHIPS, 1):
            original = chips.read(f"480L_ROM{index}")
            if original != rom.read(address, size) or original != host_memory[address:address + size]:
                raise ValueError(f"Factory ROM chip {index} differs from the original ZIP")
    return dict(firmware_archive_sha256=fingerprint(archive.read_bytes()),
                firmware_host_sha256=ROM_HOST_SHA256,
                factory_record_sha256=fingerprint(record),
                profile_sha256=fingerprint((resources / "experimental-proms.bin").read_bytes()))


def gains_db(source, pcm, hz):
    # Fit the fundamental even when a neighbour is not a coherent FFT bin.
    phase = (2 * np.pi * hz / RATE) * np.arange(WARMUP, FRAMES)
    basis = np.column_stack((np.sin(phase), np.cos(phase), np.ones_like(phase)))
    signals = np.column_stack((source[WARMUP:], pcm[WARMUP:])).astype(float)
    fit = np.linalg.lstsq(basis, signals, rcond=None)[0]
    line = np.hypot(fit[0], fit[1])
    rms = np.sqrt(np.mean(signals ** 2, axis=0))

    def levels(values):
        return [float(20 * np.log10(wet / dry)) if dry > 0 and wet > 0 else None
                for dry, wet in zip(values[:2], values[2:])]

    return {"fundamental_gain_db": levels(line), "rms_gain_db": levels(rms)}


def measure(host, binary, hz, amplitude, route, work):
    wave = np.rint(amplitude * np.sin((2 * np.pi * hz / RATE) * np.arange(FRAMES))).astype("<i4")
    source = np.zeros((FRAMES, 2), dtype="<i4")
    if route != "right":
        source[:, 0] = wave
    if route != "left":
        source[:, 1] = wave
    fixture = work / "input.bin"
    fixture.write_bytes(struct.pack("<II", FRAMES, 0) + source.tobytes())
    captures = []
    routes = []
    for block in BLOCKS:
        output = work / f"{block}.pcm"
        result = subprocess.run([host, "--prepared-pcm", binary, fixture, output, str(block)],
                                stdout=subprocess.PIPE, text=True, check=True)
        routes.append(result.stdout.strip())
        raw = output.read_bytes()
        if len(raw) != source.nbytes:
            raise ValueError(f"{hz} Hz, {block} frames: expected {source.nbytes} PCM bytes, got {len(raw)}")
        captures.append(raw)
    renders = {}
    for block, raw, host_route in zip(BLOCKS, captures, routes):
        pcm = np.frombuffer(raw, dtype="<i4").reshape(-1, 2)
        renders[block] = dict(host_route=host_route, pcm_sha256=fingerprint(raw),
                              pcm_peak_codes=np.abs(pcm.astype(np.int64)).max(axis=0).tolist(),
                              **gains_db(source, pcm, hz))
    return dict(hz=hz, input_peak_codes=amplitude, input_channels=route, renders=renders,
                blocks_identical=captures[0] == captures[1])


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--host", type=Path, help="Reuse an au_probe_smoke host with --prepared-pcm")
    probe = parser.add_mutually_exclusive_group(required=True)
    probe.add_argument("--binary", type=Path, help="Reuse a prepared 9.8 AU probe executable")
    probe.add_argument("--prepared", type=Path, help="Build a temporary AU over this native-controller directory")
    parser.add_argument("--assets", type=Path, default=ROOT, help="Checkout containing roms/ and local factory assets")
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args(argv)
    cases = [(60, amplitude, "both") for amplitude in (4096, 16000, 32768)]
    cases += [(hz, 16000, "both") for hz in sorted((*PASSBAND, *NEARBY))]
    cases += [(60, 16000, "left"), (60, 16000, "right"), (60, 0, "both")]
    report = dict(preset="9.8", sample_rate_hz=RATE, block_frames=BLOCKS,
                  settling_frames=WARMUP, measurement_frames=FRAMES - WARMUP,
                  target_db=TARGET_DB, depth_tolerance_db=DEPTH_TOLERANCE_DB,
                  passband_tolerance_db=PASSBAND_TOLERANCE_DB)
    rows = []
    with tempfile.TemporaryDirectory(prefix="verb86-9.8-") as directory:
        work = Path(directory)
        assets = args.assets.resolve()
        binary = args.binary.resolve() if args.binary else build_probe(args.prepared.resolve(), assets, work)
        report.update(au_sha256=fingerprint(binary.read_bytes()), **preset_identity(binary, assets))
        host = args.host.resolve() if args.host else work / "host"
        if args.host is None:
            subprocess.run(["clang++", "-std=c++20", "-O3", "-Wall", "-Wextra", "-Werror",
                            "-I", ROOT / "native", ROOT / "tools/au_probe_smoke.cpp",
                            "-framework", "AudioToolbox", "-framework", "CoreFoundation",
                            "-o", host], check=True)
        report["host_sha256"] = fingerprint(host.read_bytes())
        for case in cases:
            row = measure(host, binary, *case, work)
            rows.append(row)
            gains = {block: r["rms_gain_db"] for block, r in row["renders"].items()}
            print(f"{case[0]} Hz, {case[1]} codes, {case[2]}: RMS dB {gains}; "
                  f"PCM equal: {row['blocks_identical']}", flush=True)
    report["measurements"] = rows
    checks = {"factory_depth": True, "passband": True, "routing": True, "silence": True,
              "block_pcm": all(r["blocks_identical"] for r in rows)}
    for row in rows:
        for render in row["renders"].values():
            for ch, channel in enumerate(("left", "right")):
                peak = render["pcm_peak_codes"][ch]
                active = row["input_channels"] in ("both", channel)
                if not row["input_peak_codes"]:
                    checks["silence"] &= peak == 0
                elif not active:
                    checks["routing"] &= peak == 0
                else:
                    checks["routing"] &= peak > 0
                    for name in ("fundamental_gain_db", "rms_gain_db"):
                        level = render[name][ch]
                        if row["hz"] == 60:
                            checks["factory_depth"] &= (
                                level is not None and abs(level - TARGET_DB) <= DEPTH_TOLERANCE_DB
                            )
                        elif row["hz"] in PASSBAND:
                            checks["passband"] &= level is not None and abs(level) <= PASSBAND_TOLERANCE_DB
    report["checks"] = checks
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(report, indent=2, allow_nan=False) + "\n")
    print(f"{args.output}: " + ", ".join(f"{key}={'pass' if ok else 'fail'}" for key, ok in checks.items()))
    return 0 if all(checks.values()) else 1


if __name__ == "__main__":
    raise SystemExit(main())
