"""Verify the native 9.7 and 9.9 controls against the V4.10 68008."""

import argparse
import ctypes as ct
from concurrent.futures import ThreadPoolExecutor
from hashlib import sha256
import json
from pathlib import Path
import tempfile

import numpy as np

from tools.verify_native_delay_families import FactoryDelay, without_host


PROGRAMS = (87, 89)
LIMITS = (51, 51, 51, 51, 16, 48, 14, 48, 16, 48, 14, 48, 220, 31, 255, 15, 15, 1)
POSITIONS = (13, 43, 33, 48, 0, 48, 0, 37, 8, 7, 10, 42, 142, 24, 32, 8, 5, 0)
PARAMETER_DONE = 10
RIGHT_CONTROLS = (2, 3, 8, 9, 10, 11, 16)


def cases():
    rng = np.random.default_rng(480)
    noise = rng.integers(-8192, 8193, (122880, 2), dtype=np.int32)
    impulse = np.zeros_like(noise)
    impulse[512] = [16384, 0]
    impulse[16384] = [0, -16384]
    impulse[32768] = [-12000, 12000]
    for program in PROGRAMS:
        yield program, "factory-impulse", impulse[:49152], []
        yield program, "factory-noise", noise[:49152], []
        for index, value in enumerate(POSITIONS):
            if program == 89 and index in (14, 17):
                continue
            initial = [(128, 17, 0)] if program == 87 and index in RIGHT_CONTROLS else []
            # A neutral band can hide a frequency or Q error from the PCM comparison.
            if index < 4 or (index < 12 and index % 2 == 0) or index in (15, 16):
                band = index if index < 4 else (index - 4) // 2 if index < 12 else 2 * (index - 15)
                initial.append((1024, 5 + 2 * band, 36))
            yield program, f"control-{index}", noise, [
                *initial, (4097, index, value), (40960, index, 0), (81921, index, LIMITS[index]),
            ]
        yield program, "queued-edits", noise, [(8192, i, v) for i, v in enumerate(POSITIONS[:14])]
        yield program, "gain-polarities", noise, [(8192, 5, v) for v in (47, 12, 27, 0, 24)]
        yield program, "out-of-range-edits", noise, [
            (8192, 0, 65535), (32768, 5, 32767), (81920, 4, 32767),
        ]
        for band in range(4):
            q, gain = 4 + 2 * band, 5 + 2 * band
            unlink = [(128, 17, 0)] if program == 87 and band >= 2 else []
            yield program, f"band-{band + 1}-cut-limits", noise, [
                *unlink, (4097, band, 45), (4097, q, 2), (4097, gain, 0),
                (40960, band, 46), (40960, q, 0),
                (81921, band, 51), (81921, q, 6), (81921, gain, 48),
            ]
    yield 87, "link-unlink", noise, [
        (4096, 17, 0), (4096, 2, 43), (4096, 9, 41), (16384, 0, 18),
        (40960, 17, 1), (61440, 9, 0), (77312, 17, 0), (81920, 5, 35),
    ]


def compare(probe, native_states, scenario, block):
    program, name, signal, edits = scenario
    with probe.open(False, program) as original, probe.open(True, program, native_states) as native:
        original_pcm, original_events, original_cpu = probe.render(original, signal, edits, block, (PARAMETER_DONE,))
        native_pcm, native_events, native_cpu = probe.render(native, signal, edits, block, (PARAMETER_DONE,))
        completions = [sum(event[2] == PARAMETER_DONE for event in events)
                       for events in (original_events, native_events)]
        different = np.flatnonzero(np.any(original_pcm != native_pcm, axis=1))
        finished = list(probe.pages(original)) == list(probe.pages(native))
        return {
            "program": probe.slot(program), "case": name, "block": block, "edits": edits,
            "different_frames": len(different), "first_difference": int(different[0]) if len(different) else None,
            "max_pcm_delta": int(np.max(np.abs(original_pcm - native_pcm))),
            "pcm_sha256": [sha256(pcm.tobytes()).hexdigest() for pcm in (original_pcm, native_pcm)],
            "wcs_identical": finished, "host_instructions": [original_cpu, native_cpu], "completed_edits": completions,
            "passed": (not len(different) and bool(native_pcm.any()) and finished
                       and original_cpu > 0 and native_cpu == 0 and completions == [len(edits)] * 2),
        }


def verify(binary, resources, rom_dir, oracle, packed, output, jobs):
    probe = FactoryDelay(binary, resources, rom_dir, oracle)
    rows = ct.c_uint16 * 1024
    raw = (resources / "mastering-experimental-proms.bin").read_bytes()
    probe.tables = tuple(rows.from_buffer_copy(raw, offset) for offset in (0, 2048))
    with tempfile.TemporaryDirectory(prefix="verb86-native-eq-") as name:
        native_states = Path(name)
        without_host(packed, native_states, PROGRAMS)
        work = [(case, block) for case in cases() for block in (128, 256)]
        with ThreadPoolExecutor(max_workers=jobs) as pool:
            report = []
            for result in pool.map(lambda job: compare(probe, native_states, *job), work):
                report.append(result)
                if not result["passed"]:
                    print(json.dumps(result), flush=True)
    output.write_text(json.dumps(report, indent=2) + "\n")
    passed = sum(result["passed"] for result in report)
    print(f"{passed}/{len(report)} PCM, WCS and native-controller checks passed", flush=True)
    return passed == len(report)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("binary", "resources", "rom-dir", "oracle", "packed", "output"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--jobs", type=int, default=3, choices=range(1, 9))
    args = parser.parse_args()
    raise SystemExit(0 if verify(args.binary, args.resources, args.rom_dir, args.oracle, args.packed,
                                 args.output, args.jobs) else 1)
