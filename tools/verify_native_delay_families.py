"""Verify C++ host control against the ROM's single-fader LARC entry point."""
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


class FactoryDelay(DoubleDelay):
    def __init__(self, binary, resources, rom_dir, oracle_prepared=None):
        super().__init__(binary, resources, rom_dir)
        self.oracle_prepared = oracle_prepared or self.prepared
        rows = ct.c_uint16 * 1024
        self.create = self.lib.lex480_controller_create_factory_control
        self.create.argtypes = [ct.c_char_p, rows, rows, ct.POINTER(RomImages),
                                ct.c_uint, ct.c_uint8, ct.c_char_p, ct.c_size_t]
        self.create.restype = ct.c_void_p

    @staticmethod
    def slot(program):
        return f"{(program - 1) // 10 + 1}.{program % 10}"

    @contextmanager
    def open(self, native, program, prepared=None):
        error = ct.create_string_buffer(256)
        directory = (prepared if native else self.oracle_prepared) / self.slot(program)
        board = self.create(bytes(directory), *self.tables, ct.byref(self.rom), program, native, error, len(error))
        if not board:
            raise RuntimeError(error.value.decode())
        try:
            self.trace(board, True)
            if not self.prepare(board):
                raise RuntimeError(self.lib.lex480_controller_error(board).decode())
            if native:
                state = self.state(board, -1)
                if state.ram_size or state.register_count or state.instructions:
                    raise ValueError(f"{self.slot(program)} constructed a 68008")
            yield board
        finally:
            self.lib.lex480_controller_destroy(board)

    def state(self, board, cpu):
        state = CpuState()
        self.lib.lex480_controller_state(board, cpu, ct.byref(state))
        return state


EFFECTS = (
    ("pre_delay", 36, 127), ("number", 3, 9), ("slope", 106, 255), ("length", 17, 255),
    ("wander", 38, 255), ("spin", 17, 48), ("input_blend", 40, 63), ("feedback_delay", 29, 255),
    ("feedback_level", 18, 26), ("mix", 150, 255), ("diffusion", 37, 99), ("input_delay", 41, 255),
    ("highpass_l", 41, 63), ("highpass_r", 53, 63), ("signs", 1, 1),
)
PRIME_TIME = (
    ("pre_delay_l", 1033, 12499), ("pre_delay_r", 1231, 12499),
    ("feedback_l", 130, 198), ("feedback_r", 75, 198), ("cross_feedback_l", 130, 198),
    ("cross_feedback_r", 75, 198), ("mix", 170, 255), ("max_shift_l", 14, 30), ("speed_l", 61, 255),
    ("delay_window_l", 110, 999), ("input_delay_l", 530, 1999),
    ("max_shift_r", 16, 30), ("speed_r", 53, 255), ("delay_window_r", 120, 999),
    ("input_delay_r", 570, 1999), ("treble_cut", 40, 63), ("pan_l", 62, 112), ("pan_r", 48, 112),
)
FAMILIES = {"effects": (range(41, 51), EFFECTS), "prime_time": (range(141, 151), PRIME_TIME)}


def without_host(source, temporary, programs):
    code = temporary / "code"
    code.mkdir()
    for path in (source / "code").glob("instructions.dict*"):
        shutil.copy2(path, code / path.name)
    for program in programs:
        slot = FactoryDelay.slot(program)
        directory = temporary / slot
        directory.mkdir()
        for path in (source / slot).glob("z80-*"):
            shutil.copy2(path, directory / path.name)


def scenarios(family):
    programs, parameters = FAMILIES[family]
    noise = np.random.default_rng(48037).integers(-16000, 16001, (98_304, 2), dtype=np.int32)
    impulse = np.zeros_like(noise)
    impulse[[4096, 25087, 49664, 74137]] = [[28672, 0], [0, -23552], [23117, 0], [0, 14941]]

    edits = [(8192 + 1500 * index, index, value) for index, (_, value, _) in enumerate(parameters)]
    edits.extend((57_731 + 1500 * index, index, value // 2)
                 for index, (_, value, _) in enumerate(parameters))

    for program in programs:
        yield program, "factory_noise", noise[:49_152], []
        yield program, "factory_impulses", impulse, []
        yield program, "queued_controls", noise, edits

    # Individual fader comparisons include intermediate values and both endpoints.
    for index, (parameter, value, limit) in enumerate(parameters):
        changes = [(8192 + 37, index, value), (26_017, index, 0), (43_971, index, limit)]
        if family == "effects" and index == 7:
            changes.insert(0, (479, 8, 18))
        yield programs[0], parameter, noise[:65_536], changes


def board_events(events):
    # An unused ROM sink still observes a timer sample. Keep one sample per IRQ.
    result = []
    last_meter = None
    for event in events:
        if event[2] == 8 and event[1] == -1 and event[4] == 0:
            event = (event[0], -1, 28, 0, 0, event[5], 4)
        elif event[2] == 8 and event[1] >= 0:
            # Compare the SRAM transaction independently of the 68008 instruction address.
            event = (*event[:3], 0, *event[4:])
        if event[2] == 28 and event == last_meter:
            continue
        if event[2] == 28:
            last_meter = event
        result.append(event)
    return result


def check(effect, family, prepared):
    programs, _ = FAMILIES[family]
    states = []
    without_host(effect.prepared, prepared, programs)
    for program in programs:
        with effect.open(False, program) as rom, effect.open(True, program, prepared) as native:
            pages = list(effect.pages(rom))
            if pages != list(effect.pages(native)):
                raise ValueError(f"{effect.slot(program)} loaded different WCS")
            ram = []
            for processor in (0, 1):
                expected = effect.state(rom, processor)
                actual = effect.state(native, processor)
                if (expected.pc != actual.pc or expected.instructions != actual.instructions
                        or expected.interruptible_at != actual.interruptible_at
                        or list(expected.registers) != list(actual.registers)
                        or expected.ram_digest() != actual.ram_digest()):
                    raise ValueError(f"{effect.slot(program)} loaded different state for Z80 {processor}")
                ram.append(actual.ram_digest())
            states.append({"slot": effect.slot(program), "wcs": [sha256(page).hexdigest() for page in pages],
                           "z80_ram_sha256": ram})

    results = []
    for program, name, signal, changes in scenarios(family):
        slot = effect.slot(program)
        for block in (128, 256):
            with effect.open(False, program) as rom:
                expected, bus, rom_count = effect.render(rom, signal, changes, block, (8,))
            with effect.open(True, program, prepared) as native:
                pcm, observed, count = effect.render(native, signal, changes, block, (8,))
            changed_frames = 0
            if block == 128 and (changes or name == "factory_impulses"):
                comparison_input = signal if changes else np.zeros_like(signal)
                companion = [edit for edit in changes if edit[0] < 8192]
                with effect.open(False, program) as rom:
                    control, _, _ = effect.render(rom, comparison_input, companion, block)
                changed_frames = int(np.count_nonzero(np.any(expected != control, axis=1)))
                if not changed_frames:
                    raise ValueError(f"{slot} {name} has no audible response")
            delta = np.flatnonzero(np.any(pcm != expected, axis=1))
            traced, actual = board_events(bus), board_events(observed)
            if traced != actual or len(delta):
                index = next((i for i, pair in enumerate(zip(traced, actual)) if pair[0] != pair[1]),
                             min(len(traced), len(actual)))
                raise ValueError(f"{slot} {name}/{block} PCM differs in {len(delta)} frames {delta[:3]}, "
                                 f"event {index}: {traced[index:index+2]} vs {actual[index:index+2]}")
            if count or not rom_count or not np.any(pcm):
                raise ValueError(f"{slot} {name}/{block} invalid host count or PCM")
            results.append({"slot": slot, "scenario": name, "block": block, "edits": len(changes),
                            "frames": len(pcm), "native_instructions": count, "events": len(actual),
                            "response_frames": changed_frames or None,
                            "rom_instructions": rom_count, "pcm_sha256": sha256(pcm.tobytes()).hexdigest()})
        print(f"{slot} {name} matched at 128 and 256", flush=True)
    return {"family": family, "sample_rate": 48000, "states": states, "checks": results}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("family", choices=FAMILIES)
    for name in ("binary", "resources", "rom-dir", "out"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--oracle-prepared", type=Path, help="Prepared ROM states with original Prime Time DMA enabled")
    args = parser.parse_args()
    if args.family == "prime_time" and not args.oracle_prepared:
        parser.error("Prime Time comparison requires --oracle-prepared from the corrected TracePreset.java")
    effect = FactoryDelay(args.binary, args.resources, args.rom_dir, args.oracle_prepared)
    with tempfile.TemporaryDirectory(prefix="delay-z80-") as directory:
        report = check(effect, args.family, Path(directory))
    report["binary_sha256"] = sha256(args.binary.read_bytes()).hexdigest()
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_text(json.dumps(report, indent=2) + "\n")


if __name__ == "__main__":
    main()
