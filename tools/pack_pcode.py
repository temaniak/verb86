"""Share identical L4P1 instruction records across prepared programs."""

import gzip
import hashlib
import struct


def instruction_records(raw, count):
    offset = 8
    for _ in range(count):
        begin = offset
        offset += 5 + raw[offset + 4]
        operations = struct.unpack_from(">H", raw, offset)[0]
        offset += 2
        for _ in range(operations):
            offset += 2
            for _ in range(4):
                offset += 10 if raw[offset] else 1
        yield raw[begin:offset]
    if offset != len(raw):
        raise ValueError("Wrong length for the L4P1 instruction records")


class PcodePack:
    def __init__(self, directory):
        self.directory = directory
        self.records = {}
        self.tables = {}
        self.paths = {}

    def add(self, path):
        if path in self.paths:
            return self.paths[path]
        raw = path.read_bytes()
        if raw[:4] != b"L4P1" or not 8 <= len(raw) <= 128 << 20:
            raise ValueError(f"Invalid prepared instruction table {path}")
        table = self.directory / f"{hashlib.sha256(raw).hexdigest()}.indexed.gz"
        if table not in self.tables:
            count = struct.unpack_from(">I", raw, 4)[0]
            if count > 1 << 20:
                raise ValueError(f"Too many prepared instructions in {path}")
            runs = bytearray()
            first = length = 0
            # Keep each table's exact order, including repeated records.
            for record in instruction_records(raw, count):
                index = self.records.setdefault(record, len(self.records))
                if length and index != first + length:
                    runs.extend(struct.pack(">II", first, length))
                    length = 0
                if not length:
                    first = index
                length += 1
            if length:
                runs.extend(struct.pack(">II", first, length))
            self.tables[table] = struct.pack(">II", count, len(raw)) + runs
        self.paths[path] = table
        return table

    def write(self):
        # L4D1 stores a SHA-256 identity, record count, offsets and record bytes.
        # L4I1 stores that identity, original count and size, then index runs.
        offsets = bytearray(struct.pack(">I", 0))
        records = bytearray()
        for record in self.records:
            records.extend(record)
            offsets.extend(struct.pack(">I", len(records)))
        payload = offsets + records
        identity = hashlib.sha256(payload).digest()
        dictionary = b"L4D1" + identity + struct.pack(">I", len(self.records)) + payload
        if len(self.records) > 1 << 20 or len(dictionary) > 128 << 20:
            raise ValueError("The shared instruction dictionary exceeds the loader limits")
        (self.directory / "instructions.dict.gz").write_bytes(gzip.compress(dictionary, compresslevel=6, mtime=0))
        for table, index in self.tables.items():
            table.write_bytes(gzip.compress(b"L4I1" + identity + index, compresslevel=6, mtime=0))
