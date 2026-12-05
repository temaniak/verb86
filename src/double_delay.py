"""Inspect initialized Double Delay WCS and try entering the audio execution."""

import argparse
from hashlib import sha256
from pathlib import Path

from .hsp import (
    AruPromClock,
    DelayRam,
    HspBoard,
    MemoryCycle,
    MissingProms,
    UNKNOWN_AUDIO,
    WetBus,
    aru_cycles,
    bus_slots,
    decode_wcs,
)

SAMPLE_RATE = 48_000
RENDER_FRAMES = 32_000
STIMULI = (
    ("silence", (0, 0)),
    ("stereo impulse", (0x10000, 0x08000)),
    ("left impulse", (0x10000, 0)),
    ("right impulse", (0, 0x08000)),
)


def wet_schedule(programs):
    """Return WET requests in WCS fetch order, before micro-pipeline alignment."""
    events = []
    for pc, words in enumerate(zip(*programs)):
        requests = []
        for slave, word in enumerate(words):
            if not word.wet_enabled:
                continue
            if word.read_strobe:
                requests.append((pc, slave, "read", word.wet_address))
            if word.write_strobe:
                requests.append((pc, slave, "write", word.wet_address))
        if len(requests) > 1:
            raise ValueError(f"WCS slot {pc} has conflicting WET requests: {requests}")
        events.extend(requests)
    return events


class MissingArithmetic(MissingProms):
    def __init__(self, requests):
        self.requests = requests
        super().__init__()


def enter_audio_frame(programs, wet, inputs):
    """Enter frame 0 at the digital A/D port and fetch the first word on both HSPs."""
    wet.inputs = inputs
    adc = wet.read(0x1c), wet.read(0x1d)
    if adc != inputs:
        raise ValueError("Stereo input could not be staged")
    unresolved = []
    for slave, program in enumerate(programs):
        word = program[0]
        cycle = next(aru_cycles(program))
        try:
            AruPromClock().clock_addresses(cycle.control_base, cycle.coefficient_base)
        except MissingProms:
            unresolved.append((slave, word, (cycle.coefficient_base >> 3) & 0x1f,
                               cycle.read_register))
    if unresolved:
        raise MissingArithmetic(unresolved)


def dam_marker_reads(program, frames, marker=0x10000):
    """Track one externally driven DAB write through the original MMU strobes."""
    operations = tuple(
        (pc, op.relative_delay, op.word.memory_cycle)
        for pc, op in enumerate(bus_slots(program))
        if op.word.memory_cycle in (MemoryCycle.WRITE, MemoryCycle.READ)
    )
    (write_slot,) = (pc for pc, delay, mode in operations
                     if delay == 0 and mode == MemoryCycle.WRITE)
    memory = DelayRam()
    reads = []
    for frame in range(frames):
        for pc, delay, operation in operations:
            if operation == MemoryCycle.WRITE:
                memory.write(delay, marker if frame == 0 and pc == write_slot else 0)
            elif memory.read(delay) == marker:
                reads.append((frame, pc))
        memory.end_sample()
    return reads


def check_dam(programs, shifted):
    for slave, program in enumerate(programs):
        first = dam_marker_reads(program, RENDER_FRAMES)
        second = dam_marker_reads(shifted[slave], RENDER_FRAMES)
        print(f"HSP{slave} DAM read markers (frame, strobe slot): {first} -> {second}")


def try_audio(programs):
    for name, inputs in STIMULI:
        try:
            enter_audio_frame(programs, WetBus(), inputs)
        except MissingArithmetic as blocked:
            print(f"{name}, target {RENDER_FRAMES} stereo frames at {SAMPLE_RATE} Hz")
            for slave, word, pins, register in blocked.requests:
                print(f"  HSP{slave} unresolved at frame 0, WCS PC=00: "
                      f"C/={word.coefficient_n:#04x}, C pins={pins:#04x}, RA={register}, "
                      f"DP/={word.dp_n}, ACC/={word.acc_n}, SHORT/={word.short_n}")
            print(f"  {blocked}.")

        # Step the documented bus operations despite unresolved transfer-register data.
        board = HspBoard(programs)
        captured = []

        def observe(slave, pc, dab):
            word = programs[slave][pc]
            if word.wet_enabled and word.read_strobe and word.wet_address in (0x1c, 0x1d):
                captured.append(dab)

        outputs = board.frame(inputs, observe=observe), board.frame((0, 0))
        if captured != list(inputs) or any(output != (UNKNOWN_AUDIO, UNKNOWN_AUDIO)
                                           for output in outputs):
            raise RuntimeError("Unexpected data boundary during audio attempt")
        print(f"  A/D read by original WCS: {captured}. Both D/A codes unresolved.")


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("trace_directory", type=Path, help="Local output from tools/run_preset.sh")
    parser.add_argument("--attempt-wav", action="store_true",
                        help="Try silence and stereo impulse. Report the first unverified operation.")
    parser.add_argument("--check-dam", action="store_true",
                        help="Check DAM markers before and after the original host's delay update.")
    args = parser.parse_args(argv)
    blobs = [(args.trace_directory / f"hsp{slave}.wcs").read_bytes() for slave in range(2)]
    programs = [decode_wcs(wcs) for wcs in blobs]

    for slave, (blob, program) in enumerate(zip(blobs, programs)):
        dp_slots = [pc for pc, word in enumerate(program) if not word.dp_n]
        print(f"HSP{slave}: {len(program)} words, SHA-256 {sha256(blob).hexdigest()}")
        print(f"  DP/ asserted at WCS slots {dp_slots}")
    print("WET requests by WCS slot:")
    for pc, slave, direction, address in wet_schedule(programs):
        print(f"  PC={pc:02d} HSP{slave} {direction:<5} {address:#04x}")

    if args.check_dam:
        shifted = [
            decode_wcs((args.trace_directory / f"hsp{slave}-delay.wcs").read_bytes())
            for slave in range(2)
        ]
        check_dam(programs, shifted)
    if args.attempt_wav:
        try_audio(programs)
        return 2
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
