"""Compare the native Twin Delays controller with the original V4.10 controller."""
import argparse
from contextlib import contextmanager
import ctypes as ct
from hashlib import sha256
import json
from pathlib import Path
import shutil
import tempfile

import numpy as np

from src.native_controller import CpuState, Edit, Metrics, load_library


class RomImages(ct.Structure):
    _fields_ = [("host", ct.c_uint8 * 0xa0000), ("z80", ct.c_uint8 * 0xb00)]


# V4.10 word order, an audible edit, the last LARC position and the expected
# (Z80, opcode) pairs for each edit.
FADERS = (
    ("dry_l", 80, 106, ((0, 0x09),)),
    ("dry_r", 93, 106, ((1, 0x09),)),
    ("level_1_l", 80, 106, ((0, 0x09),)),
    ("level_2_r", 79, 106, ((1, 0x09),)),
    ("level_3_l", 106, 106, ((0, 0x09),)),
    ("level_4_r", 106, 106, ((1, 0x09),)),
    ("delay_1_l", 345, 16363, ((0, 0x07),)),
    ("delay_2_r", 720, 16363, ((1, 0x07),)),
    ("delay_3_l", 2400, 16363, ((0, 0x07),)),
    ("delay_4_r", 4800, 16363, ((1, 0x07),)),
    ("fine_l", 12, 49, ((0, 0x07),)),
    ("fine_r", 25, 49, ((1, 0x07),)),
    ("feedback_1_l", 149, 198, ((0, 0x09),)),
    ("feedback_2_r", 54, 198, ((1, 0x09),)),
    ("feedback_3_l_to_r", 99, 198, ((1, 0x09),)),
    ("feedback_4_r_to_l", 99, 198, ((0, 0x09),)),
    ("pan_l", 56, 112, ((1, 0x0b), (0, 0x0b))),
    ("pan_r", 56, 112, ((1, 0x0b), (0, 0x0b))),
    ("rolloff_l", 10, 63, ((0, 0x1b),)),
    ("rolloff_r", 10, 63, ((1, 0x1b),)),
    ("master", 100, 150, ((0, 0x07), (1, 0x07), (0, 0x07), (1, 0x07))),
)


class DoubleDelay:
    def __init__(self, binary, resources, rom_dir):
        self.lib = load_library(binary)
        self.prepared = resources / "prepared"
        rows = ct.c_uint16 * 1024
        prom = (resources / "experimental-proms.bin").read_bytes()
        self.tables = tuple(rows.from_buffer_copy(prom, start) for start in (0, 2048))
        self.rom = RomImages.from_buffer_copy((rom_dir / "host-68008-v410.bin").read_bytes()
                                             + (rom_dir / "hsp-z80-v410.bin").read_bytes())
        self.create = self.lib.lex480_controller_create_twin_delays
        self.create.argtypes = [ct.c_char_p, rows, rows, ct.POINTER(RomImages), ct.c_uint, ct.c_uint8,
                                ct.c_char_p, ct.c_size_t]
        self.create.restype = ct.c_void_p
        self.prepare = self.lib.lex480_controller_prepare_audio
        self.prepare.argtypes, self.prepare.restype = [ct.c_void_p], ct.c_bool
        self.trace = self.lib.lex480_controller_set_event_trace
        self.trace.argtypes, self.trace.restype = [ct.c_void_p, ct.c_bool], None

    @contextmanager
    def open(self, native, program=52, prepared=None):
        error = ct.create_string_buffer(256)
        folder = (prepared or self.prepared) / f"6.{program % 10}"
        board = self.create(bytes(folder), *self.tables, ct.byref(self.rom), program, native, error, len(error))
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
                    raise ValueError("A native Twin Delays program instantiated a 68008")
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

    def render(self, board, signal, changes, block, extra_events=()):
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
            for e in events[:count.value]:
                if e.kind in (0, 1, 3, 4, 5, 6, 7, 11) or e.kind in extra_events:
                    ordered_events.append((e.tick, e.slave, e.kind, e.pc, e.address, e.value, e.size))
                elif e.kind == 28 or (e.kind == 8 and e.address == 0):
                    # The stock ROM publishes the peak word to six unused
                    # sinks at address zero. Compare one actual sample per IRQ.
                    meter = (e.tick, -1, 28, 0, 0, e.value, 4)
                    if not ordered_events or ordered_events[-1] != meter:
                        ordered_events.append(meter)
        # A scheduler pass can log one Z80 ahead of the other. The event ticks
        # and the order on each individual bus are the observed timing.
        ordered_events.sort(key=lambda event: (event[0], event[1]))
        return pcm, ordered_events, host_instructions


def check(effect):
    frames = 48_000
    hit = 8192
    impulse = np.zeros((frames, 2), dtype=np.int32)
    impulse[hit] = [32768, 24576]
    long_noise = np.random.default_rng(480).integers(-16000, 16000, (2 * frames, 2), dtype=np.int32)
    noise = long_noise[:frames]
    single = [(2085, 6, 345)]
    scenarios = [
        ("factory", impulse, []),
        ("left_time", impulse, single),
        ("live_noise", noise, single),
        ("queued_edits", noise, [(2085, 6, 999), (2085, 6, 601), (2160, 6, 400), (12000, 6, 313)]),
        ("master_fine_limits", noise, [(1000, 20, 1), (4500, 10, 49), (9000, 6, 997),
                                       (11005, 6, 0), (15000, 20, 150), (21037, 6, 16363)]),
        ("delay_saturation", long_noise, [(983, 20, 54), (2205, 6, 15734),
                                          (3500, 20, 53), (5201, 7, 15887),
                                          (6000, 20, 52), (7805, 8, 16043),
                                          (9000, 20, 51), (10901, 9, 16202)]),
        ("mixed_edits", noise, [(2085, 20, 57), (2085, 16, 29), (2086, 19, 62),
                               (2090, 11, 35), (2092, 14, 11), (2092, 5, 42),
                               (3205, 7, 714), (3217, 0, 25), (4530, 17, 255)]),
    ]
    fader_irqs = {}
    for parameter, (name, value, limit, irqs) in enumerate(FADERS):
        edits = [(2085, parameter, value), (36021, parameter, 0), (38517, parameter, limit),
                 (41099, parameter, 0x7fff), (43829, parameter, 0xffff)]
        scenarios.append((name, noise, edits))
        fader_irqs[name] = irqs * len(edits)
    with effect.open(False) as rom, effect.open(True) as native:
        pages = list(effect.pages(rom))
        if pages != list(effect.pages(native)):
            raise ValueError("The Z80 loader built different WCS pages")
    report = {"sample_rate": 48000, "wcs_sha256": [sha256(p).hexdigest() for p in pages], "checks": []}

    for block in (128, 256):
        with effect.open(False) as rom:
            baseline, _, _ = effect.render(rom, noise, [], block)
        for name, signal, changes in scenarios:
            with effect.open(False) as rom, effect.open(True) as native:
                ref, ref_events, ref_count = effect.render(rom, signal, changes, block)
                pcm, events, count = effect.render(native, signal, changes, block)
            different = np.flatnonzero(np.any(pcm != ref, axis=1))
            if len(different):
                raise ValueError(f"{name}/{block}: PCM differs from ROM at frame {different[0]}")
            if events != ref_events:
                raise ValueError(f"{name}/{block}: ordered DSP or meter events differ from ROM")
            if count != 0:
                raise ValueError(f"{name}/{block}: the native controller executed 68008 instructions")
            irqs = tuple((event[1], event[5]) for event in events if event[2] == 3)
            if changes == single and (irqs != ((0, 7),) or count >= ref_count):
                raise ValueError(f"{name}/{block}: expected one native delay command")
            row = {"scenario": name, "block": block, "frames": len(pcm),
                   "bus_events": len(events), "mailbox_irqs": len(irqs),
                   "host_instructions": {"rom_larc": ref_count, "native": count},
                   "pcm_sha256": sha256(pcm.tobytes()).hexdigest()}
            if name in fader_irqs:
                if irqs != fader_irqs[name] or count >= ref_count:
                    raise ValueError(f"{name}/{block}: expected the native LARC command sequence")
                stop = changes[1][0]
                changed_frames = int(np.count_nonzero(np.any(pcm[:stop] != baseline[:stop], axis=1)))
                if changed_frames == 0:
                    raise ValueError(f"{name}/{block}: the first edit did not change the PCM")
                row["parameter"] = changes[0][1]
                row["changed_frames_after_first_edit"] = changed_frames
            if name in ("factory", "left_time"):
                delays = [int(np.flatnonzero(pcm[hit:, c])[0]) for c in range(2)]
                row["first_echo_frames_from_input"] = delays
                want = [1254, 1542] if name == "factory" else [1382, 1542]
                if delays != want:
                    raise ValueError(f"{name}/{block}: first echoes {delays}, expected {want}")
            report["checks"].append(row)
    return report


def check_bank(effect, z80_prepared):
    # Create a separate preparation tree with only Z80 material. The oracle
    # keeps the original files and runs the actual 68008.
    code = z80_prepared / "code"
    code.mkdir()
    for file in (effect.prepared / "code").glob("instructions.dict*"):
        shutil.copy2(file, code / file.name)
    signal = np.random.default_rng(6003).integers(-60000, 60000, (98_304, 2), dtype=np.int32)
    signal = signal * (((np.arange(len(signal)) // 137) % 8 + 1)[:, None]) // 8
    signal = signal.astype(np.int32)
    automated = [(3205 + 1537 * index, index, fader[1]) for index, fader in enumerate(FADERS)]
    automated += [(42_117, 20, 54), (42_117, 6, 15734), (42_118, 17, 103),
                  (42_130, 10, 0xffff), (42_137, 12, 0), (42_149, 18, 63)]
    results = []
    for number in range(51, 61):
        slot = f"6.{number % 10}"
        folder = z80_prepared / slot
        folder.mkdir()
        for file in (effect.prepared / slot).glob("z80-*"):
            shutil.copy2(file, folder / file.name)
        with effect.open(False, number) as rom, effect.open(True, number, z80_prepared) as native:
            pages = list(effect.pages(rom))
            if pages != list(effect.pages(native)):
                raise ValueError(f"{slot}: the Z80 loader built different WCS pages")
        row = {"slot": slot, "wcs_sha256": [sha256(p).hexdigest() for p in pages], "checks": []}
        for block in (128, 256):
            for name, changes in (("factory", []), ("automation", automated)):
                with effect.open(False, number) as rom, effect.open(True, number, z80_prepared) as native:
                    reference, ref_events, ref_count = effect.render(rom, signal, changes, block)
                    pcm, events, count = effect.render(native, signal, changes, block)
                if not np.any(pcm) or not np.array_equal(pcm, reference):
                    differences = np.flatnonzero(np.any(pcm != reference, axis=1))
                    raise ValueError(f"{slot}/{name}/{block}: PCM mismatch at frames {differences[:6]}")
                if events != ref_events or count or not ref_count:
                    raise ValueError(f"{slot}/{name}/{block}: DSP, input meter or host execution mismatch")
                peak_samples = [event for event in events if event[2] == 28]
                if not peak_samples or len(peak_samples) != sum(event[2] == 7 for event in events):
                    raise ValueError(f"{slot}/{name}/{block}: expected one peak sample per IRQ")
                row["checks"].append({"scenario": name, "block": block, "frames": len(pcm),
                                      "edits": len(changes), "input_peak_samples": len(peak_samples),
                                      "host_instructions": {"rom_larc": ref_count, "native": count},
                                      "pcm_sha256": sha256(pcm.tobytes()).hexdigest()})
        results.append(row)
    return results


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", required=True, type=Path)
    parser.add_argument("--resources", required=True, type=Path)
    parser.add_argument("--rom-dir", required=True, type=Path)
    parser.add_argument("--out", type=Path)
    args = parser.parse_args()
    effect = DoubleDelay(args.binary, args.resources, args.rom_dir)
    report = check(effect)
    with tempfile.TemporaryDirectory(prefix="twin-delays-z80-") as directory:
        report["bank"] = check_bank(effect, Path(directory))
    report["binary_sha256"] = sha256(args.binary.read_bytes()).hexdigest()
    result = json.dumps(report, indent=2)
    if args.out:
        args.out.parent.mkdir(parents=True, exist_ok=True)
        args.out.write_text(result + "\n")
    print(result)


if __name__ == "__main__":
    main()
