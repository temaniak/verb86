"""Regression for the factory 4.1–4.5 Plate MIX wet endpoint in the internal AU host."""

import argparse
import array
import os
from pathlib import Path
import re
import struct
import subprocess
import tempfile

BLOCK = 128
HIT = 8192
FRAMES = 32768


def check(host, baseline, candidate, rom):
    with tempfile.TemporaryDirectory(prefix="verb86-plate-mix-") as directory:
        root = Path(directory)
        selection = root / "rom.txt"
        selection.write_text(str(rom))
        signal = array.array("i", [0]) * (2 * FRAMES)
        signal[2 * HIT:2 * HIT + 2] = array.array("i", [65536, 65536])
        fixture, plan, pcm, timing = (root / name for name in ("in.bin", "plan.txt", "out.pcm", "time.csv"))
        fixture.write_bytes(struct.pack("<II", FRAMES, 0) + signal.tobytes())

        def render(image, rate, program, number, mix):
            commands = [
                f"0 program {program}", "0 set 247 100", "0 kill-dry 1", "0 init 0",
                "0 rom-read 2 1", f"0 present {number}", "0 set 0 120", "0 set 20 0", "0 set 21 0",
            ]
            if mix is not None:
                commands.append(f"0 set 19 {mix}")
            commands += ["1024 get 0 120", "1024 get 20 0", "1024 get 21 0"]
            plan.write_text("\n".join(commands) + "\n")
            result = subprocess.run(
                [host, "--factory-plan", image, fixture, plan, pcm, timing, str(BLOCK)],
                capture_output=True, text=True, timeout=30,
                env=dict(os.environ, LEX480_ROM_SELECTION_FILE=str(selection), VERB86_AU_QA_RATE=str(rate)),
            )
            if result.returncode:
                raise RuntimeError(f"{image}: {rate=} {program=} {mix=}: {result.stderr}")

            latency = int(re.search(r"latency_samples\s+(\d+)", result.stdout)[1])
            return latency, pcm.read_bytes()

        for rate in (44100, 48000, 96000):
            for program, number in ((23, 31), (34, 32), (35, 33), (36, 34), (37, 35)):
                lat, before = render(baseline, rate, program, number, None)
                _, full_wet = render(baseline, rate, program, number, 255)
                _, partial_before = render(baseline, rate, program, number, 253)
                new_lat, after = render(candidate, rate, program, number, None)
                _, explicitly_254 = render(candidate, rate, program, number, 254)
                _, partial_after = render(candidate, rate, program, number, 253)
                early_end = 8 * (HIT + lat + rate // 100)
                tail_start = 8 * (HIT + lat + round(.120 * rate))
                context = (rate, number)
                assert new_lat == lat, context
                assert any(before[:early_end]) and not any(after[:early_end]), context
                assert any(after[tail_start:]), context
                assert after == full_wet == explicitly_254, context
                assert before[early_end:] == after[early_end:], context
                assert partial_before == partial_after and any(partial_after[:early_end]), context

            # Preserve the near-wet setting on an out-of-scope non-Plate program.
            _, original = render(baseline, rate, 16, 23, 254)
            _, unchanged = render(candidate, rate, 16, 23, 254)
            assert original == unchanged, rate
            print(f"{rate} Hz: five Plates lose dry attack; tail, partial mix and non-Plate control match")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("host", "baseline", "candidate", "rom"):
        parser.add_argument("--" + name, type=lambda s: Path(s).resolve(), required=True)
    args = parser.parse_args()
    check(args.host, args.baseline, args.candidate, args.rom)
