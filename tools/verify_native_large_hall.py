"""Verify Large Hall 1.1 against the real V4.10 LARC controller."""
import argparse
from contextlib import contextmanager
import ctypes as ct
from hashlib import sha256
import json
from pathlib import Path
import shutil
import tempfile

import numpy as np

from src.native_controller import CpuState
from tools.verify_native_double_delay import DoubleDelay, RomImages


CONTROLS = (
    ("size", 31, 31), ("mix", 100, 255), ("rt_mid", 27, 63), ("bass_multiply", 2, 9),
    ("pre_delay", 24, 255), ("spread", 45, 255), ("shape", 32, 255),
    ("echo_1_time", 28, 255), ("echo_1_level", 18, 26),
    ("echo_2_time", 38, 255), ("echo_2_level", 16, 26),
    ("echo_3_time", 48, 255), ("echo_3_level", 14, 26),
    ("echo_4_time", 58, 255), ("echo_4_level", 12, 26),
    ("echo_5_time", 68, 255), ("echo_5_level", 10, 26),
    ("echo_6_time", 78, 255), ("echo_6_level", 8, 26),
    ("hf_cutoff", 43, 63), ("crossover", 17, 63), ("rt_hf_cutoff", 56, 63),
    ("diffusion", 35, 99), ("decay_optimization", 16, 19),
)


class LargeHall(DoubleDelay):
    def __init__(self, binary, resources, rom_dir):
        super().__init__(binary, resources, rom_dir)
        rows = ct.c_uint16 * 1024
        self.create = self.lib.lex480_controller_create_large_hall
        self.create.argtypes = [ct.c_char_p, rows, rows, ct.POINTER(RomImages), ct.c_uint8,
                                ct.c_char_p, ct.c_size_t]
        self.create.restype = ct.c_void_p

    @contextmanager
    def open(self, native, native_prepared=None):
        folder = (native_prepared if native and native_prepared else self.prepared) / "1.1"
        error = ct.create_string_buffer(256)
        board = self.create(bytes(folder), *self.tables, ct.byref(self.rom), native, error, len(error))
        if not board:
            raise RuntimeError(error.value.decode())
        try:
            self.trace(board, True)
            if not self.prepare(board):
                raise RuntimeError(self.lib.lex480_controller_error(board).decode())
            if native:
                state = CpuState()
                self.lib.lex480_controller_state(board, -1, ct.byref(state))
                if state.instructions or state.ram_size or state.register_count:
                    raise ValueError("A native Large Hall program instantiated a 68008")
            yield board
        finally:
            self.lib.lex480_controller_destroy(board)


def z80_only(source, target):
    folder = target / "1.1"
    code = target / "code"
    folder.mkdir()
    code.mkdir()
    for path in (source / "1.1").glob("z80-*"):
        shutil.copy2(path, folder / path.name)
    for path in (source / "code").glob("instructions.dict*"):
        shutil.copy2(path, code / path.name)


def board_events(events):
    # The ROM trace can label a pending interrupt with the paused 68008 PC.
    # Compare its time independently of which foreground controller is used.
    return [event[:3] + (0,) + event[4:] if event[2] in (24, 25) else event
            for event in events if event[2] != 28]


def compare(effect, native_prepared, name, signal, changes, block=128):
    with effect.open(False) as rom, effect.open(True, native_prepared) as native:
        # Include the ports, bus grant and DMA actions during warm Size reloads.
        extra_events = tuple(range(14, 27)) if any(parameter == 0 for _, parameter, _ in changes) else ()
        ref, expected, ref_count = effect.render(rom, signal, changes, block, extra_events)
        pcm, observed, count = effect.render(native, signal, changes, block, extra_events)
    different = np.flatnonzero(np.any(pcm != ref, axis=1))
    expected, observed = board_events(expected), board_events(observed)
    if expected != observed:
        index = next((index for index, pair in enumerate(zip(expected, observed)) if pair[0] != pair[1]),
                     min(len(expected), len(observed)))
        raise ValueError(f"{name}/{block} event {index}: {expected[index:index+2]} vs {observed[index:index+2]}"
                         f"; {len(different)} different PCM frames, first {different[:3]}")
    if len(different):
        raise ValueError(f"{name}/{block} PCM differs from ROM at frame {different[0]}")
    if count or not ref_count:
        raise ValueError(f"{name}/{block} unexpected 68008 instruction counts {ref_count} {count}")
    return {"scenario": name, "block": block, "edits": len(changes), "frames": len(pcm),
            "rom_instructions": ref_count, "native_instructions": count, "events": len(observed),
            "interrupts": sum(event[2] == 3 for event in observed), "pcm_sha256": sha256(pcm.tobytes()).hexdigest()}


def check(effect, native_prepared):
    z80_only(effect.prepared, native_prepared)
    with effect.open(False) as rom, effect.open(True, native_prepared) as native:
        pages = list(effect.pages(rom))
        if pages != list(effect.pages(native)):
            raise ValueError("The native loader built different WCS pages")
        for processor in (0, 1):
            reference = CpuState()
            candidate = CpuState()
            effect.lib.lex480_controller_state(rom, processor, ct.byref(reference))
            effect.lib.lex480_controller_state(native, processor, ct.byref(candidate))
            if (reference.ram_digest() != candidate.ram_digest() or list(reference.registers) != list(candidate.registers)
                    or reference.pc != candidate.pc or reference.instructions != candidate.instructions
                    or reference.interruptible_at != candidate.interruptible_at):
                raise ValueError(f"Native loader left different starting state in Z80 {processor}")
    rng = np.random.default_rng(48011)
    noise = rng.integers(-16000, 16001, (98_304, 2), dtype=np.int32)
    impulse = np.zeros_like(noise)
    impulse[[4096, 25088, 49664, 74240]] = [24576, -16384]
    scenarios = [("factory", noise[:32768], []), ("factory_impulses", impulse, [])]
    for index, (name, value, limit) in enumerate(CONTROLS):
        edits = [(8192 + 21, index, value), (26_017, index, 0), (43_971, index, limit)]
        if 7 <= index < 19 and index % 2:
            edits.insert(0, (479, index + 1, 18))
        scenarios.append((name, noise[:65536], edits))
    scenarios.extend([
        ("size_cycle", impulse, [(8192, 0, 31), (32301, 0, 0), (56521, 0, 30)]),
        ("size_noop", noise[:32768], [(8192, 0, 30)]),
        ("edits_during_reload", noise, [(8192, 0, 21), (8192, 4, 239), (8193, 3, 8),
                                        (8456, 22, 46), (8535, 6, 250), (8541, 23, 18),
                                        (8543, 0, 2), (8553, 5, 250), (8573, 2, 11),
                                        (43_917, 5, 43), (45_301, 23, 2), (55_731, 4, 0x7fff),
                                        (72_403, 4, 0xffff)]),
    ])
    results = []
    for name, signal, changes in scenarios:
        for block in (128, 256):
            results.append(compare(effect, native_prepared, name, signal, changes, block))
        print(f"{name} matches ROM LARC at 128 and 256 frames", flush=True)
    size_positions = [
        compare(effect, native_prepared, f"size_{size}", noise[:16384], [(8192, 0, size)])
        for size in range(32)
    ]
    # Slide the same Size reload across two complete periods of the ~2 ms IRQ5 timer.
    irq_phases = [
        compare(effect, native_prepared, f"size_at_frame_{frame}", noise[:8192], [(frame, 0, 31)])
        for frame in range(768, 963)
    ]
    pre_delay_signal = rng.integers(-16000, 16001, (262144, 2), dtype=np.int32)
    pre_delay_sweeps = []
    for mode in (2, 16):
        edits = [(128, 23, mode)] + [(1024 * (position + 1) - 128, 4, position) for position in range(256)]
        pre_delay_sweeps.append(compare(effect, native_prepared, f"pre_delay_mode_{mode}", pre_delay_signal, edits))
    print("All Size positions, timer phases and Pre-Delay positions match ROM LARC", flush=True)
    return {"sample_rate": 48000, "wcs_sha256": [sha256(page).hexdigest() for page in pages],
            "checks": results, "size_positions": size_positions, "size_irq_phases": irq_phases,
            "pre_delay_sweeps": pre_delay_sweeps}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for key in ("binary", "resources", "rom-dir", "out"):
        parser.add_argument("--" + key, required=True, type=Path)
    args = parser.parse_args()
    effect = LargeHall(args.binary, args.resources, args.rom_dir)
    with tempfile.TemporaryDirectory(prefix="large-hall-z80-") as directory:
        report = check(effect, Path(directory))
    report["binary_sha256"] = sha256(args.binary.read_bytes()).hexdigest()
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_text(json.dumps(report, indent=2) + "\n")
    print(args.out)


if __name__ == "__main__":
    main()
