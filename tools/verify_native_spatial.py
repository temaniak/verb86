"""Verify In/Out, Panorama, Pink Noise and Binaural against ROM 4.10."""
import argparse
from hashlib import sha256
import json
from pathlib import Path
import tempfile

import numpy as np

from tools.verify_native_delay_families import FactoryDelay, board_events, without_host


PROGRAMS = {
    81: ("In/Out", ()),
    90: ("Panorama", (
        ("mix", 255), ("effect_level", 254), ("low_frequency_boost", 254),
        ("left_input", 254), ("right_input", 254), ("angle", 23),
    )),
    169: ("Pink Noise", (("level", 26),)),
    170: ("Binaural", (
        ("dry_level", 106), ("reverb_level", 106), ("early_reflections", 106),
        *((f"echo_{echo}_{setting}", maximum) for echo in range(1, 7)
          for setting, maximum in (("delay", 1200), ("level", 26))),
        ("dry_width", 39), ("reverb_width", 39), ("dry_rolloff", 63),
        ("diffusion", 99), ("wet_rolloff", 63), ("early_rolloff", 63),
        ("early_width", 1), ("input_calibration", 106), ("reflections_width", 39),
        ("diffusion_rolloff", 63),
    )),
}


def baseline_edits(program, target):
    if program == 90:
        # Keep the effected path available when comparing routing parameters.
        words = ((0, 0, 128), (2, 1, 200))
    elif program == 170:
        # The factory program has Wet and Early off. Open both paths to check
        # taps, widths and filters on unequal stereo input.
        if target >= 18:
            # Isolate the wet/early paths for the tail controls.
            words = ((320, 0, 0), (1100, 1, 100), (1900, 2, 100), (2700, 22, 101),
                     (2990, 17, 50), (3080, 19, 62), (3170, 20, 61), (3520, 24, 57), (3590, 18, 98))
        else:
            words = ((0, 0, 90), (1, 1, 100), (2, 2, 100), (3, 22, 100))
    else:
        words = ()
    return [word for word in words if word[1] != target]


def verify_start(effect, program, prepared):
    with effect.open(False, program) as rom, effect.open(True, program, prepared) as native:
        pages = list(effect.pages(rom))
        if pages != list(effect.pages(native)):
            raise ValueError(f"{effect.slot(program)} loaded different WCS")
        for processor in (0, 1):
            oracle, actual = effect.state(rom, processor), effect.state(native, processor)
            if (oracle.pc != actual.pc or oracle.instructions != actual.instructions
                    or oracle.interruptible_at != actual.interruptible_at
                    or list(oracle.registers) != list(actual.registers)
                    or oracle.ram_digest() != actual.ram_digest()):
                raise ValueError(f"{effect.slot(program)} cold Z80 {processor} state differs")
    return [sha256(page).hexdigest() for page in pages]


def compare(effect, program, prepared, signal, changes, block):
    with effect.open(False, program) as rom:
        reference, expected, rom_count = effect.render(rom, signal, changes, block, (12, 13))
    with effect.open(True, program, prepared) as native:
        pcm, observed, count = effect.render(native, signal, changes, block, (12, 13))
    if count or not rom_count:
        raise ValueError(f"Unexpected host instruction counts {count} vs {rom_count}")
    mismatch = np.flatnonzero(np.any(pcm != reference, axis=1))
    traced, actual = board_events(expected), board_events(observed)
    if traced != actual or len(mismatch):
        event = next((i for i, pair in enumerate(zip(traced, actual)) if pair[0] != pair[1]),
                     min(len(traced), len(actual)))
        raise ValueError(f"{len(mismatch)} different PCM frames {mismatch[:6]}, "
                         f"event {event} {traced[event:event+1]} vs {actual[event:event+1]}")
    return pcm, len(actual)


def verify(effect, prepared):
    noise = np.random.default_rng(48037).integers(-16_000, 16_001, (32_768, 2), dtype=np.int32)
    impulse = np.zeros_like(noise)
    impulse[[4096, 12_477, 20_720, 29_771]] = [[28672, 0], [0, -23552], [23117, 0], [0, 14941]]
    silence = np.zeros_like(noise)
    wet_input = np.random.default_rng(515).integers(-45_000, 45_001, (98_304, 2), dtype=np.int32)
    wet_input[:6000] = 0
    without_host(effect.prepared, prepared, PROGRAMS)

    report = {}
    for program, (name, faders) in PROGRAMS.items():
        slot = effect.slot(program)
        result = {"algorithm": name, "wcs": verify_start(effect, program, prepared), "checks": []}

        def run(scenario, signal, changes, control):
            independent = None
            for block in (128, 256):
                try:
                    pcm, events = compare(effect, program, prepared, signal, changes, block)
                except (RuntimeError, ValueError) as err:
                    raise ValueError(f"{slot} {scenario} at {block}: {err}") from err
                if independent is not None and not np.array_equal(independent, pcm):
                    raise ValueError(f"{slot} {scenario} changes with block size")
                independent = pcm
                response = int(np.count_nonzero(np.any(pcm != control, axis=1))) if control is not None else None
                if response == 0:
                    raise ValueError(f"{slot} {scenario} has no audible response")
                result["checks"].append({
                    "scenario": scenario, "block": block, "frames": len(pcm),
                    "events": events, "response_frames": response,
                    "pcm_sha256": sha256(pcm.tobytes()).hexdigest(),
                })
            print(f"{slot} {scenario} matched at 128 and 256", flush=True)

        run("factory_noise", noise, [], silence)
        run("factory_impulses", impulse, [], silence)
        if program == 169:
            run("generator_with_silent_input", silence, [], silence)
        for parameter, (label, maximum) in enumerate(faders):
            signal = silence if program == 169 else wet_input if program == 170 and parameter >= 18 else noise
            companion = baseline_edits(program, parameter)
            with effect.open(False, program) as rom:
                baseline, _, _ = effect.render(rom, signal, companion, 128)
            times = (4133, 28_317, 51_645, 75_923) if signal is wet_input else (4133, 12_821, 19_913, 26_515)
            values = (maximum // 2, 0, maximum, 0xffff)
            changes = [*companion, *((frame, parameter, value) for frame, value in zip(times, values))]
            run(label, signal, changes, baseline)
        if faders:
            queued = [(4097 + 6067 * (i // 12), i, maximum // 3) for i, (_, maximum) in enumerate(faders)]
            run("queued_faders", noise, queued, None)
        report[slot] = result
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("binary", "resources", "rom-dir", "out"):
        parser.add_argument("--" + name, type=Path, required=True)
    args = parser.parse_args()
    effect = FactoryDelay(args.binary, args.resources, args.rom_dir)
    with tempfile.TemporaryDirectory(prefix="spatial-z80-") as directory:
        report = verify(effect, Path(directory))
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_text(json.dumps({
        "binary_sha256": sha256(args.binary.read_bytes()).hexdigest(),
        "native_68008_instructions": 0, "sample_rate": 48000, "programs": report,
    }, indent=2) + "\n")


if __name__ == "__main__":
    main()
