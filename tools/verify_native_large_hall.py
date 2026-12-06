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

from src.catalog import load_catalog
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
    def __init__(self, binary, resources, rom_dir, program=None):
        super().__init__(binary, resources, rom_dir)
        rows = ct.c_uint16 * 1024
        self.creation_args = []
        self.slot = "1.1"
        arguments = [ct.c_char_p, rows, rows, ct.POINTER(RomImages)]
        if program is None:
            self.create = self.lib.lex480_controller_create_large_hall
        else:
            self.slot = program["slot"]
            self.create = self.lib.lex480_controller_create_factory_control
            self.creation_args = [(program["bank"] - 1) * 10 + program["program"]]
            arguments.append(ct.c_uint)
        self.create.argtypes = arguments + [ct.c_uint8, ct.c_char_p, ct.c_size_t]
        self.create.restype = ct.c_void_p

    @contextmanager
    def open(self, native, native_prepared=None):
        folder = (native_prepared if native and native_prepared else self.prepared) / self.slot
        error = ct.create_string_buffer(256)
        board = self.create(bytes(folder), *self.tables, ct.byref(self.rom), *self.creation_args, native, error, len(error))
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


def z80_only(source, target, slot):
    folder = target / slot
    code = target / "code"
    folder.mkdir()
    code.mkdir(exist_ok=True)
    for path in (source / slot).glob("z80-*"):
        shutil.copy2(path, folder / path.name)
    for path in (source / "code").glob("instructions.dict*"):
        shutil.copy2(path, code / path.name)


def board_events(events):
    # The ROM trace can label a pending interrupt with the paused 68008 PC.
    # Compare its time independently of which foreground controller is used.
    return [event[:3] + (0,) + event[4:] if event[2] in (8, 24, 25) else event
            for event in events if event[2] != 28 and (event[2] != 8 or event[1] >= 0)]


def compare(effect, native_prepared, name, signal, changes, block=128):
    with effect.open(False) as rom, effect.open(True, native_prepared) as native:
        # Include the ports, bus grant and DMA actions during warm Size reloads.
        extra_events = (8,)
        if any(parameter == 0 for _, parameter, _ in changes):
            extra_events += tuple(range(14, 27))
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


def compare_start(effect, native_prepared):
    z80_only(effect.prepared, native_prepared, effect.slot)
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
                raise ValueError(f"{effect.slot} native loader left different starting state in Z80 {processor}")
    return pages


def check(effect, native_prepared):
    pages = compare_start(effect, native_prepared)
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


def check_bank(args, prepared):
    catalog = load_catalog(args.rom_dir / "host-68008-v410.bin")
    algorithm = {"large-hall": 2, "room-plate": 6, "random-hall": 0x67, "ambience": 0x68}[args.bank]
    hall_programs = [program for program in catalog["programs"] if program["algorithm"] == algorithm]
    rng = np.random.default_rng(48002)
    noise = rng.integers(-16000, 16001, (98_304, 2), dtype=np.int32)
    impulse = np.zeros_like(noise)
    impulse[4096] = [28672, 0]
    impulse[49664] = [0, -23552]
    if algorithm == 0x68:
        controls = {0: 30, 1: 160, 2: 29, 3: 100, 4: 26, 5: 40, 6: 88, 7: 45, 9: 701, 10: 803}
        changes = [(8192 + 4096 * i, index, value) for i, (index, value) in enumerate(controls.items())]
        changes.extend([(64_000, 0, 0), (64_127, 9, 201), (79_515, 0, 44), (86_003, 0, 44)])
    elif algorithm == 0x67:
        controls = (24, 160, 35, 7, 126, 67, 45, 80, 19, 51, 22, 79, 10, 52, 18, 19,
                    40, 53, 65, 16, 29, 103, None, 155, 91)
        changes = [(8192 + 2048 * index, index, value) for index, value in enumerate(controls)
                   if value is not None]
        changes.extend([(64_000, 0, 0), (64_127, 4, 201), (83_525, 0, 38), (88_903, 0, 38)])
    else:
        changes = [(8192 + 2048 * index, index, value) for index, (_, value, _) in enumerate(CONTROLS)
                   if algorithm == 2 or not 11 <= index <= 18]
        changes.extend([(64_000, 0, 0), (64_127, 4, 201), (82_667, 0, 31)])
    for program in hall_programs:
        effect = LargeHall(args.binary, args.resources, args.rom_dir, program)
        pages = compare_start(effect, prepared)
        results = []
        for block in (128, 256):
            results.append(compare(effect, prepared, "impulses", impulse, [], block))
            results.append(compare(effect, prepared, "all_controls", noise, changes, block))
        print(f'{effect.slot} factory and all controls match ROM LARC', flush=True)
        yield {"slot": effect.slot, "wcs": [sha256(page).hexdigest() for page in pages], "checks": results}


def check_infinite(args, prepared):
    catalog = load_catalog(args.rom_dir / "host-68008-v410.bin")
    cases = (
        ("11.1", "release_during_entry", 98_304, [(3201, 2, 64), (3800, 2, 43)]),
        ("11.1", "edit_during_burst_and_size_reset", 196_608,
         [(3201, 2, 64), (8911, 0, 37), (15_137, 23, 111), (23_013, 15, 51),
          (27_000, 19, 14), (54_673, 0, 0)]),
        ("11.1", "settled_release_and_reentry", 1_119_968,
         [(3201, 2, 64), (420_037, 1, 191), (525_211, 1, 255), (825_037, 2, 43),
          (991_521, 2, 64)]),
        ("11.1", "repeat_infinite_at_sustain", 997_824,
         [(3201, 2, 64), (825_037, 2, 64)]),
        ("11.1", "startup_input_gate_target", 210_048,
         [(127, 22, 255), (3201, 2, 64), (29_871, 22, 190), (68_117, 2, 43)]),
        ("14.0", "infinite_other_preset", 741_600,
         [(3201, 2, 64), (25301, 24, 31), (650_013, 2, 28)]),
    )
    rng = np.random.default_rng(48067)
    effects = {}
    results = []
    for slot, name, frames, changes in cases:
        if slot not in effects:
            program = next(item for item in catalog["programs"] if item["slot"] == slot)
            effect = LargeHall(args.binary, args.resources, args.rom_dir, program)
            compare_start(effect, prepared)
            effects[slot] = effect
        signal = rng.integers(-16000, 16001, (frames, 2), dtype=np.int32)
        for block in (128, 256):
            row = compare(effects[slot], prepared, name, signal, changes, block)
            results.append({"slot": slot, **row})
        print(f"{slot} {name} matches ROM LARC", flush=True)
    return {"sample_rate": 48000, "infinite": results}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for key in ("binary", "resources", "rom-dir", "out"):
        parser.add_argument("--" + key, required=True, type=Path)
    scenarios = parser.add_mutually_exclusive_group()
    scenarios.add_argument("--bank", choices=("large-hall", "room-plate", "random-hall", "ambience"),
                           help="Compare every preset in the selected family")
    scenarios.add_argument("--infinite", action="store_true", help="Compare Random Hall freeze, release and Size during hold")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="large-hall-z80-") as directory:
        if args.infinite:
            report = check_infinite(args, Path(directory))
        elif args.bank:
            report = {"sample_rate": 48000, "bank": list(check_bank(args, Path(directory)))}
        else:
            effect = LargeHall(args.binary, args.resources, args.rom_dir)
            report = check(effect, Path(directory))
    report["binary_sha256"] = sha256(args.binary.read_bytes()).hexdigest()
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_text(json.dumps(report, indent=2) + "\n")
    print(args.out)


if __name__ == "__main__":
    main()
