"""Prepare private CPU start states and decoded instruction tables with local Ghidra."""

import argparse
import json
from pathlib import Path
from time import perf_counter

from src.live_engine import FirmwareSession, PACK_CODE


def prepare(preset, output, frames, edits, *, bounded_startup=False):
    edits = sorted(edits, key=lambda edit: edit[0])
    if frames < 1 or any(not 0 <= frame < frames for frame, _, _ in edits):
        raise ValueError("Preparation edits must fall inside the exercise")
    output.mkdir(parents=True, exist_ok=True)
    start = perf_counter()
    with (output / "ghidra-console.log").open("w") as log, FirmwareSession(
            preset, log, bounded_startup=bounded_startup) as firmware:
        firmware.command("E")
        previous = 0
        for frame in sorted({*range(0, frames, 256), *(at for at, _, _ in edits), frames}):
            if frame > previous:
                data = bytearray((frame - previous) * PACK_CODE.size)
                for at in range(previous, frame):
                    if at % 5003 == 0:
                        PACK_CODE.pack_into(data, (at - previous) * PACK_CODE.size, 0x9000, 0x5000)
                firmware.command("B " + data.hex())
                firmware.writes.clear()
            for at, index, value in edits:
                if at == frame:
                    firmware.command(f"P {index} {value}")
                    firmware.writes.clear()
            previous = frame
    result = {"preset": preset, "prepared": str(firmware.directory / "native-controller"),
              "exercise_frames": frames, "exercise_edits": edits, "bounded_startup": bounded_startup,
              "prepare_s": perf_counter() - start}
    (output / "report.json").write_text(json.dumps(result, indent=2) + "\n")
    return result


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("--preset", default="1.1")
    parser.add_argument("--frames", type=int, default=56_000)
    parser.add_argument("--bounded-startup", action="store_true")
    parser.add_argument("--edit", action="append", nargs=3, type=lambda token: int(token, 0), default=[])
    args = parser.parse_args(argv)
    print(prepare(args.preset, args.output, args.frames, args.edit, bounded_startup=args.bounded_startup)["prepared"])


if __name__ == "__main__":
    main()
