"""Verify V4.10 Stereo Adjust control, Flip & Swap and DC correction."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import ctypes as ct
from hashlib import sha256
import json
from pathlib import Path
import tempfile

import numpy as np

from tools.verify_native_delay_families import FactoryDelay, without_host


PROGRAM = 82
RATE = 48_000
PARAMETER_DONE = 10
FADERS = (
    ("stereo-level", 220, 170), ("fine-level", 31, 15), ("stereo-bass", 49, 25),
    ("rom-word-3", 49, 25), ("left-treble", 49, 25), ("right-treble", 49, 25),
    ("spatial-eq", 49, 25), ("bass-crossover", 63, 4), ("stereo-treble-crossover", 63, 32),
    ("independent-treble-crossover", 63, 32), ("stereo-treble", 49, 25),
    ("rotation", 127, 64), ("balance", 255, 128), ("de-emphasis", 1, 0), ("11-us-delay", 1, 0),
    ("flip-and-swap", 3, 0), ("left-dc-offset", 198, 99), ("right-dc-offset", 198, 99),
    ("automatic-dc-cut", 2, 0), ("shuffler", 29, 0), ("shelf", 4, 0),
)
PULSES = ((8192, 16384, 0), (16_384, 0, 16384), (24_576, -16384, 0), (32_768, 0, -16384))


def scenarios():
    frames = 49152
    rng = np.random.default_rng(48092)
    noise = rng.integers(-8192, 8193, (frames, 2), dtype=np.int32)
    impulse = np.zeros_like(noise)
    for frame, left, right in PULSES:
        impulse[frame] = (left, right)
    routes = (
        ((16384, 0), (0, 16384)), ((16384, 0), (0, -16384)),
        ((0, 16384), (16384, 0)), ((0, 16384), (-16384, 0)),
    )

    yield "factory", noise, [], None
    for index, (name, last, default) in enumerate(FADERS):
        middle = last // 2 + last // 4
        words = [default, 0, last, middle, default]
        initial = [(1024, 18, 1)] if index in (16, 17) else []
        if index in (7, 8, 9):
            driver = (2, 10, 4)[index - 7]
            initial.append((1024, driver, 34))
        if index == 20:
            initial.append((1024, 19, 20))
        yield name, noise, [*initial, *((4099 + 8192 * i, index, value) for i, value in enumerate(words))], None

    for mode, route in enumerate(routes):
        expected = np.array([*route, *np.negative(route)], dtype=np.int32)
        yield f"route-{mode}", impulse, [(4191, 15, mode)], expected
    yield "route-transition", noise, [(4096 + 8192 * i, 15, word) for i, word in enumerate((3, 1, 2, 3, 0))], None
    yield "level-and-fine", noise, [(4096 + 8192 * i, index, word) for i, (index, word) in enumerate(
        ((1, 0), (0, 220), (1, 31), (0, 0), (0, 170), (1, 15)))], None

    drive = np.tile(np.array([17, -31], dtype=np.int32), (frames, 1))
    manual = [(4099, 18, 1), (8193, 16, 108), (16385, 17, 91), (32770, 18, 0)]
    yield "dc-hold-manual-reset", drive, manual, None


def compare(probe, states, case, block):
    name, signal, edits, route = case
    with probe.open(False, PROGRAM) as original, probe.open(True, PROGRAM, states) as native:
        original_pcm, original_events, original_cpu = probe.render(original, signal, edits, block, (PARAMETER_DONE,))
        native_pcm, native_events, native_cpu = probe.render(native, signal, edits, block, (PARAMETER_DONE,))
        pages_equal = list(probe.pages(original)) == list(probe.pages(native))
    different = np.flatnonzero(np.any(original_pcm != native_pcm, axis=1))
    completed = [sum(event[2] == PARAMETER_DONE for event in events)
                 for events in (original_events, native_events)]
    responses = []
    for frame, *_ in (PULSES if route is not None else ()):
        response = native_pcm[frame:frame+20]
        responses.append(response[np.any(response != 0, axis=1)].tolist())
    route_match = route is None or responses == [[row] for row in route.tolist()]
    if name == "dc-hold-manual-reset":
        means = [native_pcm[begin:begin + 4096].mean(axis=0).tolist() for begin in (1024, 12288, 24576, 40960)]
        manual_passed = (means[1][0] != means[0][0] and means[1][1] == means[0][1]
                         and means[2][1] != means[0][1] and means[3] == means[0])
    else:
        means, manual_passed = None, True
    return {
        "case": name, "block": block, "edits": edits, "different_frames": len(different),
        "first_difference": int(different[0]) if len(different) else None,
        "max_pcm_delta": int(np.max(np.abs(original_pcm - native_pcm))),
        "pcm_sha256": [sha256(pcm.tobytes()).hexdigest() for pcm in (original_pcm, native_pcm)],
        "wcs_identical": pages_equal, "host_instructions": [original_cpu, native_cpu], "completed_edits": completed,
        "rom_parity": (not len(different) and pages_equal and original_cpu > 0 and native_cpu == 0
                       and completed == [len(edits)] * 2),
        "route": responses if route is not None else None, "route_passed": bool(route_match),
        "manual_dc_mean_pcm18": means, "manual_dc_passed": manual_passed,
    }


def auto_null(probe, states, drive, block, seconds, transition):
    signal = np.tile(np.array(drive, dtype=np.int32), (seconds * RATE, 1))
    changes = [(8192, 18, 2)]
    if transition:
        changes += [((seconds - 4) * RATE, 18, 1), ((seconds - 2) * RATE, 18, 0)]
    pcm = []
    final = []
    host_instructions = []
    for native in (False, True):
        with probe.open(native, PROGRAM, states) as board:
            probe.trace(board, False)
            audio, _, count = probe.render(board, signal, changes, block)
            final.append([sha256(page).hexdigest() for page in probe.pages(board)])
        pcm.append(audio)
        host_instructions.append(count)
    averages = pcm[1].reshape(seconds, RATE, 2).mean(axis=1).round(3)
    auto = averages[seconds - 5 if transition else -1]
    # Require observable reduction with an input within the specified
    # correction range. This check is independent of PCM control parity.
    auto_reduced = all(abs(before) > abs(after) if before else abs(after) <= 1
                       for before, after in zip(drive, auto))
    hold_matches = not transition or np.array_equal(averages[-3], auto)
    reset_matches = not transition or np.array_equal(averages[-1], drive)
    return {
        "drive": drive, "block": block, "transitions": transition, "mean_pcm18_by_second": averages.tolist(),
        "host_instructions": host_instructions, "wcs_identical": final[0] == final[1],
        "auto_reduced_both_channels": bool(auto_reduced), "hold_matches": bool(hold_matches),
        "reset_matches": bool(reset_matches),
        "rom_parity": bool(np.array_equal(*pcm)) and final[0] == final[1] and host_instructions[1] == 0,
    }


def sweeps():
    rng = np.random.default_rng(92)
    interval = 3072
    for index, (name, last, default) in enumerate(FADERS):
        current = list(range(last + 1))
        # Start from one endpoint, walk through all legal values, then restore.
        words = [last, *current, default]
        signal = rng.integers(-2048, 2049, (interval * (len(words) + 2), 2), dtype=np.int32)
        setup = [(127, 18, 1)] if index in (16, 17) else []
        if index in (7, 8, 9):
            setup.append((1024, (2, 10, 4)[index - 7], 34))
        if index == 20:
            setup.append((1024, 19, 20))
        yield f"range-{name}", signal, [*setup, *((1 + interval * i, index, value)
                                                 for i, value in enumerate(words, 1))], None


def verify(binary, resources, rom_dir, output, jobs, seconds, sweep):
    probe = FactoryDelay(binary, resources, rom_dir)
    rows = ct.c_uint16 * 1024
    raw = (resources / "mastering-experimental-proms.bin").read_bytes()
    probe.tables = tuple(rows.from_buffer_copy(raw, i) for i in (0, 2048))
    with tempfile.TemporaryDirectory(prefix="verb86-native-stereo-") as name:
        states = Path(name)
        without_host(probe.prepared, states, (PROGRAM,))
        all_cases = (*scenarios(), *sweeps()) if sweep else tuple(scenarios())
        work = [(case, block) for case in all_cases for block in (128, 256)]
        with ThreadPoolExecutor(max_workers=jobs) as pool:
            report = []
            for result in pool.map(lambda args: compare(probe, states, *args), work):
                report.append(result)
                if not all(result[key] for key in ("rom_parity", "route_passed", "manual_dc_passed")):
                    print(json.dumps(result), flush=True)
            print(f"{sum(result['rom_parity'] for result in report)}/{len(report)} ROM control comparisons", flush=True)
            output.write_text(json.dumps({"faders_and_routes": report}, indent=2) + "\n")
            drives = [(0, 0), (4, -4), (32, -32), (-32, 32), (512, -512), (2048, -1024), (-1024, 2048)]
            dc_jobs = [(drive, 256, seconds, False) for drive in drives]
            dc_jobs.extend(((32, -32), block, seconds, True) for block in (128, 256))
            dc = []
            for result in pool.map(lambda args: auto_null(probe, states, *args), dc_jobs):
                dc.append(result)
                print("dc", result["drive"], result["block"], result["transitions"],
                      result["mean_pcm18_by_second"][-1], result["rom_parity"], flush=True)
                output.write_text(json.dumps({"faders_and_routes": report, "auto_null": dc}, indent=2) + "\n")
    # The hardware can leave a small positive residual near zero. The
    # reduction check uses the nontrivial offsets, while all runs check parity.
    auto_checks = [r for r in dc if max(map(abs, r["drive"])) >= 32]
    return (all(r["rom_parity"] and r["route_passed"] and r["manual_dc_passed"] for r in report)
            and all(r["rom_parity"] and r["hold_matches"] and r["reset_matches"] for r in dc)
            and all(r["auto_reduced_both_channels"] for r in auto_checks))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("binary", "resources", "rom-dir", "output"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--jobs", type=int, default=3, choices=range(1, 9))
    parser.add_argument("--seconds", type=int, default=16, choices=range(6, 61))
    parser.add_argument("--sweep", action="store_true", help="Also compare every legal position of each control")
    args = parser.parse_args()
    raise SystemExit(0 if verify(args.binary, args.resources, args.rom_dir, args.output, args.jobs, args.seconds, args.sweep) else 1)
