"""Generate and run the local V4.10 live engine fixtures."""

import argparse
from itertools import zip_longest
import json
from pathlib import Path
import wave

from src.experimental_render import pcm24, write_wave
from src.live_engine import load_wave, render


def compare_wave(actual, expected):
    with wave.open(str(actual), "rb") as candidate, wave.open(str(expected), "rb") as reference:
        if candidate.getparams() != reference.getparams():
            raise SystemExit(f"{actual}: WAV format or frame count differs from {expected}")
        candidate_pcm = candidate.readframes(candidate.getnframes())
        reference_pcm = reference.readframes(reference.getnframes())
        if candidate_pcm == reference_pcm:
            return
        width = candidate.getsampwidth()
        offset = next(i for i, (a, b) in enumerate(zip(candidate_pcm, reference_pcm)) if a != b)
        sample = offset // width
        start = sample * width
        a = int.from_bytes(candidate_pcm[start:start + width], "little", signed=True)
        b = int.from_bytes(reference_pcm[start:start + width], "little", signed=True)
        raise SystemExit(f"{actual}: frame {sample // 2} {'LR'[sample % 2]}, candidate {a}, reference {b}")


def compare_capture(actual, expected):
    with actual.open() as candidate, expected.open() as reference:
        for line, (got, want) in enumerate(zip_longest(candidate, reference, fillvalue=""), 1):
            if got != want:
                raise SystemExit(f"{actual.name}, line {line}: candidate {got.rstrip()!r}, reference {want.rstrip()!r}")


def compare_run(actual, expected):
    compare_wave(actual / "output.wav", expected / "output.wav")
    compare_capture(actual / "prom-provenance.csv", expected / "prom-provenance.csv")
    local, reference = (Path(json.loads((path / "report.json").read_text())["firmware_capture"])
                        for path in (actual, expected))
    for name in ("live-bus.csv", "live-cpu-state.tsv", "live-host-state.tsv"):
        if (reference / name).is_file():
            compare_capture(local / name, reference / name)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("--fixtures-only", action="store_true")
    parser.add_argument("--reference", type=Path)
    parser.add_argument("--hsp", choices=("python", "native"), default="python")
    parser.add_argument("--cpu", choices=("ghidra", "cached-z80", "cached"), default="ghidra")
    parser.add_argument("--profile", action="store_true")
    parser.add_argument("--case", action="append",
                        choices=("silence", "stereo", "stereo-repeat", "late-stock", "late-edit", "delay"))
    args = parser.parse_args(argv)
    args.output.mkdir(parents=True, exist_ok=True)
    inputs = {
        "silence": (12_000, {}),
        "stereo": (96_000, {0: (0x8000, 0x4000)}),
        "late": (24_000, {16_000: (0x9800, 0x6000)}),
        "delay": (32_000, {0: (0x10000, 0x8000)}),
    }
    for name, (frames, impulses) in inputs.items():
        stimulus = tuple(impulses.get(frame, (0, 0)) for frame in range(frames))
        write_wave(args.output / f"input-{name}.wav", pcm24(stimulus))
    if args.fixtures_only:
        return
    cases = (
        ("silence", "silence", "1.1", 128, ()),
        ("stereo", "stereo", "1.1", 128, ()),
        ("stereo-repeat", "stereo", "1.1", 257, ()),
        ("late-stock", "late", "1.1", 128, ()),
        ("late-edit", "late", "1.1", 128, ((2048, 4, 24),)),
        ("delay", "delay", "6.2", 128, ()),
    )
    for case, source, preset, block_size, edits in cases:
        if args.case and case not in args.case:
            continue
        result = render(preset, load_wave(args.output / f"input-{source}.wav"), args.output / case,
                        edits=edits, block_size=block_size, hsp=args.hsp, cpu=args.cpu, profile=args.profile)
        if args.reference:
            compare_run(args.output / case, args.reference / case)
        print(case, result["pcm_sha256"], flush=True)


if __name__ == "__main__":
    main()
