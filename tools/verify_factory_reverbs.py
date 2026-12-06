"""Check factory recall, stereo decay and warm Size against native V4.10 captures."""
import argparse
import csv
import ctypes as ct
import hashlib
import json
from pathlib import Path
import struct
import subprocess

import numpy as np

from src.native_controller import Edit, load_library
from tools.build_factory_reverbs import CANDIDATE, OUT, STAGE
from tools.build_larc_scales import scales, specs
from tools.verify_hall_tail_quality import BLOCK, LABELS, RATE, bands, burst, decay, levels, wav

GUEST_MASK = 0x3ffff
HIT = 60 * BLOCK
RETURN = 2100 * BLOCK
OTHER = 1875 * BLOCK
FADERS = [*specs(), (0, 0, "Size", "Index", "Indexed")]
HALL_SCALES = scales(STAGE / "larc-v410/maps", 2)


def audio(n, hits):
    a = np.zeros((n, 2), dtype="<i4")
    strike = burst()
    for frame in hits:
        a[frame:frame+len(strike)] = strike
    return a


def host_run(out, directory, signal, commands, *, architecture=None, env=None, block=None, binary=None, host=None):
    directory.mkdir(exist_ok=True, parents=True)
    fixture = directory / "input.bin"
    fixture.write_bytes(struct.pack("<II", len(signal), 0) + signal.tobytes())
    plan = directory / "plan.txt"
    plan.write_text("".join(f"{frame} {command}\n" for frame, command in sorted(commands, key=lambda a: a[0])))
    binary = binary or out / "Lexicon480LProbe.component/Contents/MacOS/Lexicon480LProbe"
    launcher = ["/usr/bin/arch", f"-{architecture}"] if architecture else []
    args = [*launcher, host or out / "au-factory-host", "--factory-plan", binary, fixture, plan,
            directory / "output.pcm", directory / "timing.csv"]
    if block is not None:
        args.append(str(block))
    result = subprocess.run(args, capture_output=True, text=True, env=env)
    if result.returncode:
        raise RuntimeError(result.stderr.strip())
    a = np.fromfile(directory / "output.pcm", "<i4").reshape(-1, 2)
    if len(a) != len(signal):
        raise RuntimeError("Truncated factory render")
    return a, result.stdout.splitlines()


def expected_reads(preset):
    for id_, (board, index, _, scale, _) in enumerate(FADERS):
        if board != 0 or index not in preset["faders"]:
            continue
        x = preset["words"][index]
        if scale == "Time":
            x *= 2
        elif scale in ("RtMid", "Bass"):
            x = float(HALL_SCALES[index][x].split()[1])
        yield f"get {id_} {x}"


def settled(measurement):
    ac = measurement["ac_dbfs"]
    return (ac is None or ac < -85) and max(map(abs, measurement["dc_codes"])) < 64


def independent(out, preset, signal, reference_dir, *, block=BLOCK, edit=None, actions=()):
    # Stock-only reference uses the captured controller exactly as exported.
    # Enable the live HSP word clock, without the AU's prepared driver state.
    source = Path(preset["capture"])
    reference_dir.mkdir(exist_ok=True)
    for f in source.iterdir():
        if f.suffix in (".state", ".pcode") and not (reference_dir / f.name).exists():
            (reference_dir / f.name).symlink_to(f)
    (reference_dir / "dab-feedback").touch()
    contents = out / "Lexicon480LProbe.component/Contents"
    lib = load_library(contents / "MacOS/Lexicon480LProbe")
    profiles = {0x0b: "doppler-experimental-proms.bin",
                **dict.fromkeys((0x0f, 0x32, 0x70, 0x82), "mastering-experimental-proms.bin")}
    profile = profiles.get(preset["algorithm"], "experimental-proms.bin")
    raw = (contents / "Resources" / profile).read_bytes()
    words = ct.c_uint16 * 1024
    error = ct.create_string_buffer(256)
    board = lib.lex480_controller_create(bytes(reference_dir), words.from_buffer_copy(raw[:2048]),
                                         words.from_buffer_copy(raw[2048:]), error, len(error))
    if not board:
        raise RuntimeError(error.value.decode())
    pcm = np.zeros_like(signal)
    data = (signal & GUEST_MASK).astype("<u4")
    changes = list(actions)
    if edit:
        changes.append(edit)
    events = iter(sorted(changes, key=lambda command: command[0]))
    next_edit = next(events, None)
    ptr = lambda a, t: a.ctypes.data_as(ct.POINTER(t))
    try:
        for frame in range(0, len(signal), block):
            n = min(block, len(signal)-frame)
            drop = int(frame == 0)
            due = []
            while next_edit and next_edit[0] < frame + n:
                due.append(Edit(next_edit[0] - frame, *next_edit[1:]))
                next_edit = next(events, None)
            commands = (Edit * len(due))(*due) if due else None
            count = lib.lex480_controller_render(board, ptr(data[frame:], ct.c_uint32),
                        ptr(pcm[frame+drop:], ct.c_int32), n, commands, len(due), None)
            if count != n-drop:
                raise RuntimeError(f"Native reference failed at {frame}: {lib.lex480_controller_error(board)}")
    finally:
        lib.lex480_controller_destroy(board)
    return pcm


def stock(out, work, p, catalog, signal):
    number = p["number"]
    other = 1 if number != 1 else 2
    visible = len(p["faders"])
    hidden = [i for i, (board, index, *_) in enumerate(FADERS) if board == 0 and index not in p["faders"]]
    select = [(0, f"preset {number}"), (0, f"present {number}"), (0, f"count {visible+22}"),
              *((0, f"hidden {i}") for i in hidden), *((0, s) for s in expected_reads(p))]
    if number % 2:
        select.insert(0, (0, "init 0"))
    commands = select + [(OTHER, f"preset {other}"), (RETURN, f"preset {number}"), (RETURN, f"present {number}"),
                         *((RETURN, s) for s in expected_reads(p))]
    a, names = host_run(out, work, signal, commands)
    expected_names = [f"{i['number']}\t{i['slot']} {i['name']}" for i in catalog]
    cold = independent(out, p, signal[:OTHER], work / "cold")
    late = a[HIT+len(burst()):OTHER].astype(float)
    midband = decay(a[:OTHER].astype(float), HIT+len(burst()))["oct1k"]
    final = levels(late[-RATE:])
    peak, floor = midband.get("peak_dbfs"), midband.get("last_second_dbfs")
    decline = peak-floor if peak is not None and floor is not None else None
    has_decay = peak is not None and (floor is None or decline > 40) and settled(final)
    size, mode, rt = p["words"][0], p["words"][23], p["words"][2]
    status = dict(menu=names[:-1] == expected_names, readback=len(list(expected_reads(p))),
            compared_frames=OTHER, cold_pcm=bool(np.array_equal(cold, a[:OTHER])),
            recalled_pcm=bool(np.array_equal(a[RETURN:], a[:len(a)-RETURN])),
            clean_before_strike=not bool(np.any(a[:HIT]) or np.any(a[RETURN:RETURN+HIT])),
            stereo_wet_peak=[int(x) for x in np.max(np.abs(late), axis=0)],
            clipped=int(np.sum((a <= -131072) | (a >= 131071))), midband=midband,
            rt_mid_larc=LABELS[size, 10 if mode >= 10 else 0, rt],
            tail_decay=has_decay, midband_decline_db=decline, final_second=final,
            peak_dbfs=levels(late)["peak_dbfs"], sha256=hashlib.sha256(a[:OTHER].tobytes()).hexdigest())
    status["ok"] = (all(status[k] for k in ("menu", "cold_pcm", "recalled_pcm", "clean_before_strike", "tail_decay"))
                    and min(status["stereo_wet_peak"]) > 4 and status["clipped"] == 0)
    if p["algorithm"] == 6 or p["slot"] in ("1.7", "1.9", "2.5", "1.0"):
        wav(work / "factory.wav", a[:OTHER])
    return status


def size_trial(out, work, p, program):
    start = p["words"][0]
    smallest, largest = 0, len(HALL_SCALES[0])-1
    positions = [largest, smallest, start] if start != largest else [smallest, largest-1, largest]
    gap = 1688*BLOCK
    changes = [96*BLOCK + i*gap for i in range(len(positions))]
    strikes = [at + 188*BLOCK for at in changes]
    total = changes[-1]+gap
    cmds = [(0, f"program {program}"), (0, f"present {p['number']}"), (0, f"get 45 {start}")]
    for frame, pos in zip(changes, positions):
        cmds += [(frame, f"set 45 {pos}"), (frame, f"get 45 {pos}")]
    b = burst()
    drive_lead = 5*len(b)//2
    # Keep both channels driven before, during and after each reset. Leave
    # ample silence at each target so a later reset cannot hide a stuck tail.
    drive = np.tile(np.rint(b * .5).astype("<i4"), (4, 1))
    both = []
    for fresh in (False, True):
        a = audio(total, strikes if fresh else [])
        for at in changes:
            begin = at-drive_lead
            a[begin:begin+len(drive)] = drive
        pcm, _ = host_run(out, work / ("size-hit" if fresh else "size-quiet"), a, cmds)
        both.append(pcm)
    quiet, hit = both
    checks = []
    for at, strike, pos in zip(changes, strikes, positions):
        late_end = at+gap-drive_lead
        windows = [levels(pcm[late_end-RATE:late_end].astype(float)) for pcm in (quiet, hit)]
        tail = slice(strike+len(b), strike+RATE)
        peak = np.max(np.abs(hit[tail]-quiet[tail]), axis=0)
        checks.append(dict(ok=all(map(settled, windows)) and bool(np.all(peak>4)),
                           target=HALL_SCALES[0][pos], change_frame=at, new_strike_frame=strike,
                           late_window_frames=[late_end-RATE, late_end], no_second_strike=windows[0],
                           after_second_strike=windows[1], stereo_new_wet_codes=peak.tolist()))
    same_start = bool(np.array_equal(quiet[:strikes[0]], hit[:strikes[0]]))
    clipped = sum(int(np.sum((pcm <= -131072) | (pcm >= 131071))) for pcm in both)
    return dict(ok=same_start and clipped == 0 and all(c["ok"] for c in checks), same_before_first_hit=same_start,
                clipped=clipped, factory_size=HALL_SCALES[0][start], changes=checks)


def long_decay(out, work, p):
    hit = RATE + HIT
    cmds = [(0, f"preset {p['number']}"), (0, "set 45 31"),
            (120*BLOCK, "set 3 " + HALL_SCALES[2][-1].split()[1]), (121*BLOCK, "tail-at-least 120")]
    a, _ = host_run(out, work, audio(5250*BLOCK, [hit]), cmds)
    t, power = bands(a[hit+len(burst()):].astype(float))
    bins = {s: float(10*np.log10(power["oct1k"][(t>=s)&(t<s+1)].mean())) for s in range(2, 25)}
    # Use the same interval for both programs, above the quantization floor.
    times = np.arange(2, 15)
    values = np.array([bins[s] for s in times])
    slope, intercept = np.polyfit(times, values, 1)
    r2 = float(1 - np.sum((values-(times*slope+intercept))**2) / np.sum((values-values.mean())**2))
    return dict(ok=bool(slope<0 and r2>.95 and bins[8]>-90 and np.max(np.abs(a))<131071),
                sample_rate=RATE, block=BLOCK, size_m=38, rt_word=63, fit_interval_s=[2, 15],
                fit_r2=r2, estimated_rt60_s=float(-60/slope), levels_1k_dbfs=bins)


def baseline(out):
    from tools.verify_hall_size_candidate import compare
    work = out / "baseline"
    work.mkdir(exist_ok=True)
    binary = out / "Lexicon480LProbe.component/Contents/MacOS/Lexicon480LProbe"
    quality = STAGE / "hall-size-tail-quality-v410"
    refs = quality / "mmu/live"
    delay = STAGE / "larc-all-v410/coreaudio-regression"
    cases = [(k, refs/(k+".input"), refs/(k+".pcm")) for k in ("factory", "playing-strike", "max38")]
    cases.append(("delay", delay/"delay-factory-256-fixture.pcm", delay/"delay-factory-256-result.pcm"))
    checks = [compare(out/"au-factory-host", binary, work, fixture, name, reference)
              for name, fixture, reference in cases]
    (work / "comparison.json").write_text(json.dumps(checks, indent=2) + "\n")
    return all(r["identical"] for r in checks)


def selection_state(out, catalog):
    p = next(p for p in catalog if p["slot"] == "2.1")
    work = out / "lifecycle"
    work.mkdir(exist_ok=True)
    epoch = 188 * BLOCK
    signal = audio(epoch + 3*RATE, [HIT, epoch+HIT])
    start = [(0, "preset 11"), (0, "init 0"), (0, "set 0 48"), (0, "get 0 48")]
    common = [(epoch, "present 11"), (epoch, "get 0 48"), (epoch, "count 38")]
    # AudioUnitUninitialize and Initialize must keep the selected factory plus
    # its edit, while restarting its DSP on a fresh timeline.
    restored, _ = host_run(out, work/"restored", signal, start + [(epoch, "reinit 0")] + common)
    reference, _ = host_run(out, work/"reference", signal[epoch:], start)
    transitions = [(0, "init 0"), (0, "preset 31"), (0, "preset 11"), (0, "set 0 48"),
                   (0, "set 1 1"), (0, "present 52"), (0, "set 1 0"), (0, "present 1"),
                   (0, "preset 11"), *((0, s) for s in expected_reads(p))]
    clean, _ = host_run(out, work/"coalesced", signal[epoch:], transitions)
    fresh, _ = host_run(out, work/"fresh", signal[epoch:], [(0, "preset 11")])
    report = dict(reinit_kept_preset_and_edit=bool(np.array_equal(restored[epoch:], reference)),
                  latest_recall_and_factory_defaults=bool(np.array_equal(clean, fresh)))
    (work / "state.json").write_text(json.dumps(report, indent=2) + "\n")
    return all(report.values())


def program_selector(out, catalog):
    work = out / "program-selector"
    work.mkdir(exist_ok=True)
    control = OUT / "final"
    prior = json.loads((OUT / "program-1.5.1/catalog.json").read_text())
    prior_slots = {p["slot"] for p in prior}
    signal = audio(375*BLOCK, [HIT])
    old_menu = [(p["slot"], p["number"]) for p in prior]
    results = dict(existing_program_positions=[(p["slot"], p["number"]) for p in catalog[:len(prior)]] == old_menu)
    for index, p in enumerate(catalog):
        commands = [(0, f"program {index}"), (0, f"present {p['number']}")]
        if index % 2:
            commands.insert(0, (0, "init 0"))
        if p["algorithm"] in (2, 6):
            commands.extend((0, check) for check in expected_reads(p))
        got, _ = host_run(out, work/p["slot"], signal, commands)
        if p["algorithm"] == 3:
            reference, _ = host_run(control, work/"delay-reference", signal, [(0, f"preset {p['number']}")])
        elif p["slot"] in prior_slots:
            reference = np.fromfile(control/"audits"/p["slot"]/"output.pcm", "<i4", count=signal.size).reshape(-1, 2)
        else:
            reference = independent(out, p, signal, work/p["slot"]/"cold")
        results[p["slot"]] = bool(np.array_equal(got, reference))
    # A non-zero-offset Program event must leave its following fader in the
    # destination patch. Wait on the host control side, between render calls.
    plate = next(i for i, p in enumerate(catalog) if p["slot"] == "4.1")
    late = audio(BLOCK+len(signal), [BLOCK+HIT])
    commands = [(0, f"schedule-program {plate} 37"), (0, "schedule-edit 0 90 48"),
                (BLOCK, "wait-ready 0"), (BLOCK, "present 31"), (BLOCK, "get 0 48")]
    scheduled, _ = host_run(out, work/"scheduled", late, commands)
    reference, _ = host_run(out, work/"scheduled-reference", signal, [(0, f"program {plate}"), (0, "set 0 48")])
    results["scheduled_program_and_predelay"] = bool(np.array_equal(scheduled[BLOCK:], reference))
    (work / "matches.json").write_text(json.dumps(results, indent=2) + "\n")
    print(f"{sum(results.values())}/{len(results)} Program checks", flush=True)
    return all(results.values())


def clocks(out):
    results = []
    binary = out / "Lexicon480LProbe.component/Contents/MacOS/Lexicon480LProbe"
    for repeat in range(1, 4):
        path = out / f"clock-{repeat}.csv"
        subprocess.run([out/"au-factory-host", "--factory-clock", binary, path], check=True)
        with path.open() as stream:
            data = list(csv.DictReader(stream))
        stats = {}
        for field in ("wall_ms", "scheduled_ms"):
            times = np.array([float(r[field]) for r in data])
            stats[field] = dict(p99_ms=float(np.percentile(times, 99)), max_ms=float(times.max()),
                                misses=int((times > BLOCK/48).sum()))
        results.append(dict(repeat=repeat, blocks=len(data), recalls=10, **stats))
    (out/"clock.json").write_text(json.dumps(results, indent=2) + "\n")
    return all(not r["scheduled_ms"]["misses"] for r in results)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path, default=CANDIDATE)
    parser.add_argument("--slots", nargs="*")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--size", action="store_true")
    mode.add_argument("--long", action="store_true")
    mode.add_argument("--baseline", action="store_true")
    mode.add_argument("--state", action="store_true")
    mode.add_argument("--program", action="store_true")
    mode.add_argument("--clock", action="store_true")
    options = parser.parse_args()
    out = options.out.resolve()
    if options.baseline:
        return int(not baseline(out))
    if options.clock:
        return int(not clocks(out))
    catalog = json.loads((out / "catalog.json").read_text())
    if options.state:
        return int(not selection_state(out, catalog))
    if options.program:
        return int(not program_selector(out, catalog))
    signal = audio(RETURN+OTHER, [HIT, OTHER+20*BLOCK, RETURN+HIT])
    results = {}
    path = out / ("long.json" if options.long else "size.json" if options.size else "stock.json")
    for program, p in enumerate(catalog):
        if p["algorithm"] not in (2, 6) or (options.slots and p["slot"] not in options.slots) or (options.long and p["algorithm"] != 6):
            continue
        work = out / "audits" / p["slot"]
        try:
            if options.size: row = size_trial(out, work, p, program)
            elif options.long: row = long_decay(out, work / "long", p)
            else: row = stock(out, work, p, catalog, signal)
        except (RuntimeError, ValueError) as err:
            row = dict(ok=False, error=str(err))
        results[p["slot"]] = row
        path.write_text(json.dumps(results, indent=2, allow_nan=False) + "\n")
        print(p["slot"], row["ok"], row.get("error", ""), flush=True)
    if not results:
        parser.error("No matching reverberation slots")
    return int(any(not row["ok"] for row in results.values()))


if __name__ == "__main__":
    raise SystemExit(main())
