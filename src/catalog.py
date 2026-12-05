"""Read the V4.10 factory slots and native algorithm descriptors from the local ROM."""

import argparse
from collections import Counter
from hashlib import sha256
import json
from pathlib import Path

from .hsp import WCS_BYTES

ROOT = Path(__file__).resolve().parents[1]
ROM_BASE = 0x20000
FACTORY_BANKS = 0x2101a
ALGORITHM_TABLE = 0x99d3c


class Rom:
    def __init__(self, path):
        self.data = path.read_bytes()

    def read(self, address, size):
        offset = address - ROM_BASE
        if offset < 0 or offset + size > len(self.data):
            raise ValueError(f"ROM read outside the local image at {address:06x}")
        return self.data[offset:offset + size]

    def integer(self, address, size=2):
        return int.from_bytes(self.read(address, size), "big")

    def name(self, address):
        return self.read(address, 12).decode("ascii").rstrip()


def load_catalog(path=ROOT / "roms" / "host-68008-v410.bin"):
    rom = Rom(path)
    if rom.read(0xa726e, 5) != b"V4.10":
        raise ValueError("The catalog addresses are for firmware V4.10")

    algorithms = {}
    cursor = ALGORITHM_TABLE
    while (descriptor := rom.integer(cursor, 4)) != 0:
        identifier = rom.integer(descriptor)
        if identifier in algorithms:
            raise ValueError(f"Duplicate registered algorithm ID {identifier:02x}")
        table = rom.integer(descriptor + 2, 4)
        blocks = []
        if table:
            count = rom.integer(table, 1)
            if not 1 <= count <= 6:
                raise ValueError(f"Invalid HSP count {count} in descriptor {descriptor:06x}")
            for index in range(count):
                address = rom.integer(table + 2 + 4 * index, 4)
                blocks.append({"address": address,
                               "wcs_sha256": sha256(rom.read(address, WCS_BYTES)).hexdigest(),
                               "first_object_size": rom.integer(address + WCS_BYTES)})
        algorithms[identifier] = {"id": identifier, "source": "host-rom", "descriptor": descriptor,
                                  "hsp_table": table, "hsp_blocks": blocks, "programs": []}
        cursor += 4
    for offset in range(4, 12, 2):
        identifier = rom.integer(cursor + offset)
        if identifier in algorithms:
            raise ValueError(f"Duplicate Classic Cart algorithm ID {identifier:02x}")
        algorithms[identifier] = {"id": identifier, "source": "classic-cart", "descriptor": None,
                                  "hsp_table": None, "hsp_blocks": [], "programs": []}

    banks, programs = [], []
    for bank in range(1, 22):
        address = FACTORY_BANKS + (bank - 1) * 0x18
        if rom.integer(address) != 2:
            raise ValueError(f"Invalid V4.10 bank {bank}")
        name = rom.name(ROM_BASE + rom.integer(address + 2))
        slots = []
        for program in range(1, 11):
            index = rom.integer(address + 2 + program * 2)
            if index == 0xffff:
                slots.append(None)
                continue
            record = rom.integer(ROM_BASE + index * 4, 4)
            identifier = rom.integer(record)
            parameter_count = rom.integer(record + 14)
            if identifier not in algorithms or not 0 <= parameter_count <= 64:
                raise ValueError(f"Invalid program {bank}.{program % 10} at {record:06x}")
            slot = f"{bank}.{program % 10}"
            programs.append({"slot": slot, "bank": bank, "program": program, "index": index,
                             "address": record, "name": rom.name(record + 2), "algorithm": identifier,
                             "parameters": parameter_count, "sme": bank == 7 and program >= 9})
            slots.append(slot)
            algorithms[identifier]["programs"].append(slot)
        banks.append({"bank": bank, "name": name, "slots": slots})

    if len({item["index"] for item in programs}) != len(programs):
        raise ValueError("Unexpected shared V4.10 factory pointer indices")
    return {"firmware": "4.10", "rom_sha256": sha256(rom.data).hexdigest(), "banks": banks,
            "algorithms": [algorithms[i] for i in sorted(algorithms)], "programs": programs}


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    args = parser.parse_args(argv)
    catalog = load_catalog()
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(catalog, indent=2) + "\n")
    kinds = Counter(item["source"] for item in catalog["algorithms"])
    print(f"{len(catalog['programs'])} factory slots, {kinds['host-rom']} ROM IDs and {kinds['classic-cart']} cartridge IDs")


if __name__ == "__main__":
    main()
