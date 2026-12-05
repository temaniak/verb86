"""Reconstruct the PGSEL and OP edges from a native controller bus capture."""

import argparse
import csv
import json
from pathlib import Path


PAGE_SELECT = 0x4000
CONTROL_LANE = 0x6180
WORDS = 80


def verify_page_select(prepared, trace):
    with trace.open(newline="") as file:
        rows = list(csv.DictReader(file))
    result = {}
    for slave in (0, 1):
        state = (prepared / f"z80-{slave}.state").read_bytes()
        if state[:4] != b"L481" or state[-65540:-65536] != b"\x00\x01\x00\x00":
            raise ValueError(f"Unexpected Z80 state format for HSP{slave}")
        ram = bytearray(state[-65536:])
        active = requested = ram[PAGE_SELECT] & 1
        op = ram[CONTROL_LANE + active * 0x400 + WORDS - 1] & 0x20
        expected, actual, requests = [], [], []
        fetch = 0
        for row in rows:
            if row["slave"] != str(slave):
                continue
            tick, address = int(row["zclk"]), int(row["address"], 16)
            kind = row["kind"]
            if kind == "page_select":
                actual.append([tick, int(row["bytes"], 16)])
                continue
            if not (kind == "strobe" and address == PAGE_SELECT or
                    kind == "wcs" and CONTROL_LANE <= (address & ~0x400) < CONTROL_LANE + WORDS):
                continue
            if tick < fetch:
                raise ValueError(f"Unordered WCS write for HSP{slave} at {tick}")
            for fetch in range(fetch, tick):
                new_op = ram[CONTROL_LANE + active * 0x400 + (fetch % WORDS)] & 0x20
                if new_op and not op and active != requested:
                    active = requested
                    expected.append([fetch, active])
                op = new_op
            fetch = tick
            value = int(row["bytes"], 16)
            ram[address] = value
            if address == PAGE_SELECT:
                requested = value & 1
                requests.append([tick, requested])
        deadline = max((int(row["zclk"]) for row in rows), default=0) + 1
        for at in range(fetch, deadline):
            new_op = ram[CONTROL_LANE + active * 0x400 + (at % WORDS)] & 0x20
            if new_op and not op and active != requested:
                active = requested
                expected.append([at, active])
            op = new_op
        if expected != actual:
            raise ValueError(f"HSP{slave} page transitions {actual} differ from replay {expected}")
        result[f"hsp{slave}"] = {"requests": requests, "latched": actual}
    if not any(board["latched"] for board in result.values()):
        raise ValueError("The capture contains no WCS page transition")
    return result


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("prepared", type=Path)
    parser.add_argument("trace", type=Path)
    args = parser.parse_args(argv)
    print(json.dumps(verify_page_select(args.prepared, args.trace), indent=2))


if __name__ == "__main__":
    main()
