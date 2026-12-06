"""Compare native Double Delay load and the real V4.10 single-fader handler."""
import argparse
from contextlib import contextmanager
import ctypes as ct
from hashlib import sha256
import json
from pathlib import Path

import numpy as np

from src.native_controller import CpuState, Edit, Metrics, load_library


class RomImages(ct.Structure):
    _fields_ = [("host", ct.c_uint8 * 0xa0000), ("z80", ct.c_uint8 * 0xb00)]


class DoubleDelay:
    def __init__(self, binary, resources, rom_dir):
        self.lib = load_library(binary)
        self.prepared = resources / "prepared/6.2"
        rows = ct.c_uint16 * 1024
        prom = (resources / "experimental-proms.bin").read_bytes()
        self.tables = tuple(rows.from_buffer_copy(prom, start) for start in (0, 2048))
        self.rom = RomImages.from_buffer_copy((rom_dir / "host-68008-v410.bin").read_bytes()
                                             + (rom_dir / "hsp-z80-v410.bin").read_bytes())
        self.create = self.lib.lex480_controller_create_double_delay
        self.create.argtypes = [ct.c_char_p, rows, rows, ct.POINTER(RomImages), ct.c_uint8,
                                ct.c_char_p, ct.c_size_t]
        self.create.restype = ct.c_void_p
        self.prepare = self.lib.lex480_controller_prepare_audio
        self.prepare.argtypes, self.prepare.restype = [ct.c_void_p], ct.c_bool
        self.trace = self.lib.lex480_controller_set_event_trace
        self.trace.argtypes, self.trace.restype = [ct.c_void_p, ct.c_bool], None

    @contextmanager
    def open(self, native):
        error = ct.create_string_buffer(256)
        board = self.create(bytes(self.prepared), *self.tables, ct.byref(self.rom), native, error, len(error))
        if not board:
            raise RuntimeError(error.value.decode())
        try:
            self.trace(board, True)
            if not self.prepare(board):
                raise RuntimeError(self.lib.lex480_controller_error(board).decode())
            yield board
        finally:
            self.lib.lex480_controller_destroy(board)

    def pages(self, board):
        for machine in (0, 1):
            state = CpuState()
            self.lib.lex480_controller_state(board, machine, ct.byref(state))
            lanes = (0x4300, 0x6300, 0x4280, 0x6280, 0x4180, 0x6180)
            for page in (0, 1):
                yield b"".join(ct.string_at(state.ram + addr + 0x400 * page, 80) for addr in lanes)

    def render(self, board, signal, changes, block):
        samples = (signal & 0x3ffff).astype(np.uint32)
        pcm = np.zeros_like(signal)
        ordered_events = []
        host_instructions = 0
        for start in range(0, len(signal), block):
            end = min(start + block, len(signal))
            drop = int(start == 0)
            edits = [Edit(frame - start, parameter, value)
                     for frame, parameter, value in changes if start <= frame < end]
            commands = (Edit * len(edits))(*edits) if edits else None
            metrics = Metrics()
            written = self.lib.lex480_controller_render(
                board, samples[start:end].ctypes.data_as(ct.POINTER(ct.c_uint32)),
                pcm[start+drop:end].ctypes.data_as(ct.POINTER(ct.c_int32)),
                end - start, commands, len(edits), ct.byref(metrics))
            if written != end - start - drop:
                raise RuntimeError(self.lib.lex480_controller_error(board).decode())
            host_instructions += metrics.host_instructions
            count = ct.c_uint()
            events = self.lib.lex480_controller_events(board, ct.byref(count))
            ordered_events.extend((e.tick, e.slave, e.kind, e.pc, e.address, e.value, e.size)
                                  for e in events[:count.value] if e.kind in (0, 3, 4))
        return pcm, ordered_events, host_instructions


def check(effect):
    frames = 48_000
    hit = 8192
    impulse = np.zeros((frames, 2), dtype=np.int32)
    impulse[hit] = [32768, 24576]
    noise = np.random.default_rng(480).integers(-16000, 16000, (frames, 2), dtype=np.int32)
    single = [(2085, 6, 345)]
    scenarios = [
        ("factory", impulse, []),
        ("left_time", impulse, single),
        ("live_noise", noise, single),
        ("queued_edits", noise, [(2085, 6, 999), (2085, 6, 601), (2160, 6, 400), (12000, 6, 313)]),
        ("master_fine_limits", noise, [(1000, 20, 1), (4500, 10, 49), (9000, 6, 997),
                                       (11005, 6, 0), (15000, 20, 150), (21037, 6, 16363)]),
    ]
    with effect.open(False) as rom, effect.open(True) as native:
        pages = list(effect.pages(rom))
        if pages != list(effect.pages(native)):
            raise ValueError("The Z80 loader built different WCS pages")
    report = {"sample_rate": 48000, "wcs_sha256": [sha256(p).hexdigest() for p in pages], "checks": []}

    for name, signal, changes in scenarios:
        for block in (128, 256):
            with effect.open(False) as rom, effect.open(True) as native:
                ref, ref_events, ref_count = effect.render(rom, signal, changes, block)
                pcm, events, count = effect.render(native, signal, changes, block)
            different = np.flatnonzero(np.any(pcm != ref, axis=1))
            if len(different):
                raise ValueError(f"{name}/{block}: PCM differs from ROM at frame {different[0]}")
            if events != ref_events:
                raise ValueError(f"{name}/{block}: ordered Z80 writes or IRQ differs from ROM")
            irqs = [(event[1], event[5]) for event in events if event[2] == 3]
            if changes == single and (irqs != [(0, 7)] or count >= ref_count):
                raise ValueError(f"{name}/{block}: expected one native delay command")
            row = {"scenario": name, "block": block, "frames": len(pcm),
                   "z80_events": len(events), "mailbox_irqs": len(irqs),
                   "host_instructions": {"rom_larc": ref_count, "native": count},
                   "pcm_sha256": sha256(pcm.tobytes()).hexdigest()}
            if name in ("factory", "left_time"):
                delays = [int(np.flatnonzero(pcm[hit:, c])[0]) for c in range(2)]
                row["first_echo_frames_from_input"] = delays
                want = [1254, 1542] if name == "factory" else [1382, 1542]
                if delays != want:
                    raise ValueError(f"{name}/{block}: first echoes {delays}, expected {want}")
            report["checks"].append(row)
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", required=True, type=Path)
    parser.add_argument("--resources", required=True, type=Path)
    parser.add_argument("--rom-dir", required=True, type=Path)
    parser.add_argument("--out", type=Path)
    args = parser.parse_args()
    report = check(DoubleDelay(args.binary, args.resources, args.rom_dir))
    report["binary_sha256"] = sha256(args.binary.read_bytes()).hexdigest()
    result = json.dumps(report, indent=2)
    if args.out:
        args.out.parent.mkdir(parents=True, exist_ok=True)
        args.out.write_text(result + "\n")
    print(result)


if __name__ == "__main__":
    main()
