"""Check the AU's factory menu, native audio and live edits against V4.10."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tempfile

import numpy as np

from src.catalog import load_catalog
from tools.build_factory_reverbs import CANDIDATE, PREVIOUS, ROOT
from tools.build_larc_scales import specs
from tools.verify_dabrd import input_signal
from tools.verify_factory_reverbs import audio, host_run, independent


BLOCK = 128
DOPPLER_PLAY = 73728
DOPPLER_ACTION = (DOPPLER_PLAY, 0xffff, 1)
EXECUTABLE = Path("Lexicon480LProbe.component/Contents/MacOS/Lexicon480LProbe")
EVIDENCE = ROOT / "analysis/local"
DELAY_SCALES = {index: scale for board, index, _, scale, _ in specs() if board == 1}


def automation_value(algorithm, index, word):
    if algorithm == 3:
        scale = DELAY_SCALES[index]
        if scale in ("Delay", "FineTime"):
            return (word * 832 // 100) / 100
        if scale == "Feedback":
            return word - 99
        if scale == "Master":
            return (word + 50) / 100
    return word


def native_commands():
    ready = json.loads((EVIDENCE / "catalog-audit-au-v410/ready-word-clock.json").read_text())
    commands = {p["slot"]: (7683, *p["change"]) for p in ready["programs"] if p["edit_completed"]}
    for file in ("effects-verified.json", "effects-extended-translation-verified.json"):
        for p in json.loads((EVIDENCE / "effects-au-v410" / file).read_text()):
            if p["mode"] == "word-clock" and p.get("edit", {}).get("pcm_changed"):
                commands[p["slot"]] = (2048, p["edit"]["word"], p["edit"]["value"])
    commands["9.0"] = (7683, 1, 0)  # EFF removes the opposite-polarity crossfeed.
    commands["14.9"] = (7683, 14, 166)  # Exercise the additional XOVER MIX translation.
    return commands


def stimulus(preset):
    algorithm = preset["algorithm"]
    if algorithm == 0x0b:
        time = 2 * preset["words"][1] + 4
        frames = DOPPLER_PLAY + (time * 48000 // 10) * 3 + 4096
        angle = 2 * np.pi * np.arange(frames) / 48000
        return np.rint(12000 * np.column_stack((np.sin(1000 * angle), np.sin(631 * angle)))).astype("<i4")
    if algorithm in (0x69, 0x6a, 0x6b):
        return input_signal(algorithm, np.zeros((1, 2), dtype="<i4"))
    frames = 143360 if algorithm == 3 else 102400
    signal = np.zeros((frames, 2), dtype="<i4")
    if algorithm == 0x05:
        signal[8192, 1] = 16384
    elif algorithm != 0x78:
        signal[16384, 0] = 22000
        signal[40960, 1] = 18000
    return signal


def stock_and_edit(out, position, preset, edit, environment, temporary):
    slot = preset["slot"]
    directory = temporary / slot
    directory.mkdir()
    algorithm = preset["algorithm"]
    number = preset["number"]
    faders = {int(index): identifier for index, identifier in preset["parameter_ids"].items()}
    count = 47 if algorithm == 3 else len(faders) + 23
    defaults = [(0, f"get {identifier} {automation_value(algorithm, index, preset['words'][index])}")
                for index, identifier in faders.items()]
    signal = stimulus(preset)
    start = [(0, f"program {position}"), (0, "init 0"), (0, "rom-read 2 1"),
             (0, f"present {number}"), (0, f"count {count}"), *defaults]
    reference_source = {**preset, "capture": preset["prepared"]} if algorithm in (0x0f, 0x32, 0x70, 0x82) else preset
    actions = ()
    if algorithm == 0x0b:
        start.append((DOPPLER_PLAY, "doppler-play 1"))
        reference_source = {**preset, "capture": preset["prepared"]}
        actions = (DOPPLER_ACTION,)
    got, _ = host_run(out, directory / "stock", signal, start, env=environment, block=BLOCK)
    expected = independent(out, reference_source, signal, directory / "guest", block=BLOCK, actions=actions)
    values = {"factory_pcm": bool(np.array_equal(got, expected)),
              "clipped_samples": int(np.count_nonzero((got <= -0x20000) | (got >= 0x1ffff))),
              "pcm_sha256": hashlib.sha256(got.tobytes()).hexdigest()}
    direct = np.vstack((np.zeros((1, 2), dtype=signal.dtype), signal[:-1]))
    if algorithm == 4:
        # A sample through the In/Out microcode and a sample from the AU's
        # word-clock pipeline. Neither channel's level may change.
        native_dry = np.vstack((np.zeros((2, 2), dtype=signal.dtype), signal[:-2]))
        values["native_route"] = bool(np.array_equal(got, native_dry))
    else:
        values["native_route"] = bool(np.any(got) and np.any(got != direct))
    if algorithm == 0x13:
        values["stereo_crossfeed"] = bool(np.min(got[16384:16512, 1]) < -4
                                         and np.min(got[40960:41088, 0]) < -4)
    if edit:
        at, index, word = edit
        identifier = faders[index]
        value = automation_value(algorithm, index, word)
        block_start = at - at % BLOCK
        edited_plan = [*start, (block_start, f"schedule-edit {identifier} {at % BLOCK} {value}"),
                       (block_start + BLOCK, f"get {identifier} {value}")]
        edited, _ = host_run(out, directory / "edit", signal, edited_plan, env=environment, block=BLOCK)
        edit_source = {**preset, "capture": preset["prepared"]} if algorithm == 0x12 else reference_source
        reference = independent(out, edit_source, signal, directory / "guest-edit", block=BLOCK, edit=edit, actions=actions)
        values["edit_parameter"] = identifier
        values["edit_word"] = word
        values["edit_pcm"] = bool(np.array_equal(edited, reference))
        values["edit_changed_frames"] = int(np.count_nonzero(np.any(got != edited, axis=1)))
        if algorithm == 0x13:
            values["stereo_crossfeed"] &= bool(np.max(np.abs(edited[16384:16512, 1])) <= 4
                                              and np.max(np.abs(edited[40960:41088, 0])) <= 4)
    return values


def audit(out, previous, slots=None, *, previous_verb86=None):
    catalogue = json.loads((out / "catalog.json").read_text())
    old = json.loads((previous / "catalog.json").read_text())
    rom = load_catalog()
    firmware_slots = {p["slot"]: p for p in rom["programs"] if p["bank"] <= 17}
    choices = [(p["slot"], p["number"]) for p in catalogue]
    assert choices[:len(old)] == [(p["slot"], p["number"]) for p in old]
    assert len(set(choices)) == len(choices)
    assert all(firmware_slots[p["slot"]]["algorithm"] == p["algorithm"] for p in catalogue)
    banks = json.loads((out / "bank-menu.json").read_text())
    bank_slots = [[p["slot"] for p in bank["programs"]] for bank in banks]
    expected_banks = [[s for s in bank["slots"] if s in dict(choices)] for bank in rom["banks"]]
    assert bank_slots == [bank for bank in expected_banks if bank]
    binary = out / EXECUTABLE
    menu = subprocess.check_output([out / "au-factory-host", "--program-menu", binary], text=True).splitlines()
    assert menu == [f"Program {len(catalogue)}, FactoryPresets {len(catalogue)}",
                    *(f"{index}\t{p['number']}\t{p['slot']} {p['name']}" for index, p in enumerate(catalogue))]
    edits = native_commands()
    for p in catalogue:
        if p["algorithm"] == 0x12:
            edits[p["slot"]] = (7683, 0, p["words"][0] + 512)
        if p["algorithm"] == 0x0b:
            edits[p["slot"]] = (8192, 0, 0)
        if p["algorithm"] == 0x0f:
            edits[p["slot"]] = (8192, 0, p["words"][0] + 6)
        if p["algorithm"] in (0x32, 0x70):
            edits[p["slot"]] = (8192, 5, 48)
        if p["algorithm"] == 0x82:
            edits[p["slot"]] = (8192, 12, 0)
    results = {"au_sha256": hashlib.sha256(binary.read_bytes()).hexdigest(), "sample_rate": 48000,
               "block": BLOCK, "program_count": len(catalogue), "menu_matches": True, "programs": {}}
    with tempfile.TemporaryDirectory(prefix="480l-builtin-audit-") as name:
        work = Path(name)
        selection = work / "rom.txt"
        selection.write_text(str(ROOT / "roms/480L-v410.zip"))
        environment = dict(os.environ, LEX480_ROM_SELECTION_FILE=str(selection))

        def verify(pair):
            index, preset = pair
            slot = preset["slot"]
            try:
                if index >= len(old):
                    values = stock_and_edit(out, index, preset, edits.get(slot), environment, work)
                    values["ok"] = (values["factory_pcm"] and values["native_route"]
                                    and values.get("stereo_crossfeed", True) and values["clipped_samples"] == 0
                                    and (not preset["faders"] or
                                         values.get("edit_pcm", False) and values["edit_changed_frames"] > 0))
                else:
                    signal = audio(48000, [4096, 28672])
                    plan = [(0, f"program {index}"), (0, "init 0"), (0, "rom-read 2 1")]
                    # The prior verb86 release provides the audible baseline
                    # for the published programs. Its internal 9.2 is available
                    # only in the companion reference probe.
                    prior = {}
                    if previous_verb86 and slot != "9.2":
                        prior["binary"], prior["host"] = previous_verb86
                    before, _ = host_run(previous, work / slot / "before", signal, plan,
                                         env=environment, block=BLOCK, **prior)
                    after, _ = host_run(out, work / slot / "after", signal, plan, env=environment, block=BLOCK)
                    match = bool(np.array_equal(before, after))
                    values = {"factory_pcm": match, "ok": match}
            except RuntimeError as error:
                values = {"ok": False, "error": str(error)}
            print(slot, values, flush=True)
            return slot, values

        selected = ((index, preset) for index, preset in enumerate(catalogue) if not slots or preset["slot"] in slots)
        with ThreadPoolExecutor(max_workers=3) as executor:
            results["programs"] = dict(executor.map(verify, selected))
    results["passed"] = sum(p["ok"] for p in results["programs"].values())
    (out / "builtin-au-audit.json").write_text(json.dumps(results, indent=2) + "\n")
    print(f"{results['passed']}/{len(results['programs'])} factory program checks passed", flush=True)
    return results["passed"] == len(results["programs"]) > 0


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path, default=CANDIDATE)
    parser.add_argument("--previous", type=Path, default=PREVIOUS)
    parser.add_argument("--slots", nargs="+")
    parser.add_argument("--previous-verb86", type=Path, nargs=2, metavar=("BINARY", "HOST"),
                        help="Use the previous production AU and its matching test host for published slots")
    args = parser.parse_args()
    raise SystemExit(0 if audit(args.out.resolve(), args.previous.resolve(), args.slots,
                                previous_verb86=args.previous_verb86) else 1)
