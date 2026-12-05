"""Exercise the local V4.10 Random Hall and Ambience through the factory AU host."""
import argparse
import csv
import hashlib
import json
import math
from pathlib import Path
import tempfile

import numpy as np

from tools.build_factory_reverbs import CANDIDATE, EXTENDED_MAPS, OUT
from tools.build_larc_scales import EXTENDED, scales
from tools.verify_factory_reverbs import BLOCK, RATE, audio, host_run, independent, levels, wav
from tools.verify_hall_tail_quality import bands, burst


HIT = 60 * BLOCK
FIRST_EXTENDED_ID = 46
IDS = {(alg, word): id_ for id_, (alg, word) in enumerate(
    ((alg, i) for alg, items in EXTENDED.items() for i, *_ in items), FIRST_EXTENDED_ID)}


def load_displays():
    maps, dependent = {}, {}
    for alg, (slot, _) in EXTENDED_MAPS.items():
        path = OUT / "random-ambience-probes" / f"larc-{slot}"
        maps[alg] = scales(path, alg)
        with (path / "size-dependent.tsv").open() as stream:
            for row in csv.DictReader(stream, delimiter="\t"):
                key = (alg, *(int(row[k]) for k in ("size", "mode", "index", "word")))
                dependent[key] = row["display"]
    return maps, dependent


def value(alg, index, word, maps):
    scale = next(scale for i, _, scale, _ in EXTENDED[alg] if i == index)
    if scale == "Time":
        return 2 * word
    if scale == "FineTime":
        return word * 832 // 100 / 100
    if scale == "Bass":
        return float(maps[alg][index][word].split()[1])
    return word


def display(alg, index, words, maps, dependent):
    mode = 10 if alg == 103 and words[19] >= 10 else 0
    word = words[index]
    return dependent.get((alg, words[0], mode, index, word), maps[alg][index][word])


def readbacks(preset, frame, maps, dependent):
    alg, words = preset["algorithm"], preset["words"]
    for index in preset["faders"]:
        id_ = IDS[alg, index]
        special = preset.get("factory_only", {}).get(str(index))
        if special:
            yield frame, f"get {id_} {special['au_value']}"
            yield frame, f"label {id_} {special['display']}"
        else:
            yield frame, f"get {id_} {value(alg, index, words[index], maps)}"
            yield frame, f"label {id_} {display(alg, index, words, maps, dependent)}"


def stock(out, work, p, program, catalogue, maps, dependent):
    alg, number = p["algorithm"], p["number"]
    reverb_time = float(display(alg, 2, p["words"], maps, dependent).split()[1])
    bass = max(1.0, value(alg, 3, p["words"][3], maps)) if alg == 103 else 1
    end = max(10, math.ceil(reverb_time * bass * 1.65 + 1)) * RATE
    end = (end + BLOCK-1) // BLOCK * BLOCK
    recall = end + 155 * BLOCK
    again = 2 * RATE
    drive = audio(recall + again, [HIT, end + HIT, recall + HIT])
    cmds = [(0, f"program {program}"), (0, f"present {number}"), (0, f"count {22+len(p['faders'])}"),
            (0, "hidden 45"), *((0, f"hidden {id_}") for (family, idx), id_ in IDS.items()
                                  if family != alg or idx not in p["faders"]),
            *readbacks(p, 0, maps, dependent), (end, "program 1"), (end, "present 52"),
            (recall, f"preset {number}"), (recall, f"present {number}"),
            *readbacks(p, recall, maps, dependent)]
    if program % 2:
        cmds.insert(0, (0, "init 0"))
    wet, names = host_run(out, work, drive, cmds)
    factory_menu = [f"{item['number']}\t{item['slot']} {item['name']}" for item in catalogue]
    cold = independent(out, p, drive[:end], work / "cold")
    tail = wet[HIT+len(burst()):end]
    peaks = np.max(np.abs(tail), axis=0).tolist()
    early_db, floor = levels(tail[:RATE])["ac_dbfs"], levels(tail[-RATE:])
    decline = None if early_db is None or floor["ac_dbfs"] is None else early_db - floor["ac_dbfs"]
    # Report the DC component separately from audible AC decay. Both the
    # fixture and the AU use the unfiltered 18-bit firmware output.
    status = dict(program=program, factory_pcm=bool(np.array_equal(wet[:end], cold)),
                  recalled_pcm=bool(np.array_equal(wet[recall:], wet[:again])),
                  quiet_before_hit=not bool(np.any(wet[:HIT])), menu=names[:-1] == factory_menu,
                  peak_wet_codes=peaks, stereo=not bool(np.array_equal(tail[:, 0], tail[:, 1])),
                  clipped=int(np.sum((wet <= -131072) | (wet >= 131071))),
                  nominal_seconds=reverb_time, measured_seconds=end/RATE,
                  tail_decayed=early_db is not None and (decline is None or decline > 32),
                  tail_drop_db=decline, final_second=floor, sha256=hashlib.sha256(cold.tobytes()).hexdigest())
    status["ok"] = (all(status[k] for k in ("factory_pcm", "recalled_pcm", "quiet_before_hit", "menu", "stereo", "tail_decayed"))
                    and min(peaks) > 4 and not status["clipped"])
    if p["slot"] in ("11.1", "11.7", "13.1", "13.7", "13.0", "14.0"):
        wav(out / "audition" / f"{p['slot']}-factory.wav", wet[:end])
    return status


def size_cycle(out, work, p, program, maps, dependent):
    # Each leg is long enough to show a stuck wet output after the restart.
    # A quiet replay isolates the contribution of the post-change stimulus.
    gap = 1690 * BLOCK
    changes = [112 * BLOCK + n * gap for n in range(3)]
    hits = [at + 205 * BLOCK for at in changes]
    alg = p["algorithm"]
    id_ = IDS[alg, 0]
    words = p["words"].copy()
    largest = len(maps[alg][0]) - 1
    if words[0] == largest:
        positions = [0, 7, largest]
    elif words[0] == 0:
        positions = [largest, 7, 0]
    else:
        positions = [largest, 0, words[0]]
    cmds = [(0, f"program {program}")]
    for at, target in zip(changes, positions):
        words[0] = target
        cmds.extend([(at, f"set {id_} {target}"), (at, f"get {id_} {target}"),
                     (at, f"label {id_} {maps[alg][0][target]}"),
                     (at, f"label {IDS[alg, 2]} {display(alg, 2, words, maps, dependent)}")])
        if alg == 103:
            cmds.append((at, f"label {IDS[alg, 5]} {display(alg, 5, words, maps, dependent)}"))
    both = []
    for fresh in (False, True):
        signal = audio(changes[-1] + gap, hits if fresh else [])
        for at in changes:
            signal[at-2*len(burst()):at+len(burst())] = np.tile(burst()//2, (3, 1))
        pcm, _ = host_run(out, work / ("new" if fresh else "quiet"), signal, cmds)
        both.append(pcm)
    quiet, fresh = both
    legs = []
    for at, hit, target in zip(changes, hits, positions):
        end = at + gap - 3 * len(burst())
        section = slice(hit + len(burst()), hit + RATE)
        peak = np.max(np.abs(fresh[section]-quiet[section]), axis=0).tolist()
        floors = [levels(x[end-RATE:end]) for x in both]
        silent, after = floors
        small_residual = ((silent["ac_dbfs"] is None or silent["ac_dbfs"] < -80) and
                          max(map(abs, silent["dc_codes"])) < 1024)
        new_start = levels(fresh[section] - quiet[section])["ac_dbfs"]
        decline = (new_start - after["ac_dbfs"] if new_start is not None and after["ac_dbfs"] is not None else None)
        legs.append(dict(size=maps[alg][0][target], new_wet_codes=peak, final_second=floors,
                         new_wet_drop_db=decline, quiet_control=small_residual,
                         ok=min(peak)>4 and small_residual and (decline is None or decline > 8)))
    clipped = sum(int(np.sum((a <= -131072) | (a >= 131071))) for a in both)
    correct = bool(np.array_equal(fresh[:hits[0]], quiet[:hits[0]]))
    if p["slot"] in ("11.1", "11.7", "13.1", "13.7", "13.0", "14.0", "14.7"):
        wav(out/"audition"/f"{p['slot']}-size.wav", fresh)
    return dict(ok=correct and not clipped and all(leg["ok"] for leg in legs), same_before_first_hit=correct,
                clipped=clipped, legs=legs)


def live_controls(out, work, p, program, maps, dependent):
    alg, words = p["algorithm"], p["words"]
    targets = ({2: 63, 6: 15, 5: 240, 16: 7, 4: 36, 3: 9, 17: 56, 15: 7, 18: 15, 19: 12, 1: 100,
                8: 24, 10: 24, 12: 24, 14: 24, 20: 15, 21: 190, 7: 80, 9: 80, 11: 80, 13: 80, 24: 200, 23: 88}
               if alg == 103 else {2: 63, 3: 30, 4: 5, 7: 20, 1: 100, 5: 10, 6: 190, 9: 750, 10: 750})
    # Echo delay requires its return level. Dry Delay needs audible dry.
    pair = {7: (8, 24), 9: (10, 24), 11: (12, 24), 13: (14, 24)} if alg == 103 else {10: (1, 100)}
    change = 85 * BLOCK
    drive = audio(800 * BLOCK, [HIT, 230 * BLOCK, 540 * BLOCK])
    cache = {}
    rows = {}
    for index, name, _, _ in EXTENDED[alg]:
        if index not in targets or index not in p["faders"]:
            continue
        target = targets[index]
        before = pair.get(index)
        prefix = [(0, f"program {program}")]
        if before:
            i, word = before
            prefix.append((0, f"set {IDS[alg, i]} {value(alg, i, word, maps)}"))
        if before not in cache:
            cache[before], _ = host_run(out, work / f"control-{index}", drive, prefix)
        expected = words.copy()
        if before:
            expected[before[0]] = before[1]
        expected[index] = target
        public = value(alg, index, target, maps)
        id_ = IDS[alg, index]
        label = display(alg, index, expected, maps, dependent)
        commands = prefix + [(change, f"set {id_} {public}"), (change, f"get {id_} {public}"),
                             (change, f"label {id_} {label}")]
        if alg == 104 and index == 5:
            commands.append((change, f"parse {id_} 48 48"))
        try:
            after, _ = host_run(out, work / f"edit-{index}", drive, commands)
            differ = int(np.count_nonzero(after[change:] != cache[before][change:]))
            same_start = bool(np.array_equal(after[:change], cache[before][:change]))
            rows[name] = dict(ok=bool(differ and same_start), id=id_, word=target, label=label,
                              differing_samples=differ, same_before_edit=same_start)
        except RuntimeError as error:
            rows[name] = dict(ok=False, id=id_, word=target, error=str(error))
    for key, special in p.get("factory_only", {}).items():
        i = int(key)
        id_ = IDS[alg, i]
        commands = [(0, f"program {program}"), (0, f"set {id_} {len(maps[alg][i])-1}"),
                    (change, f"set {id_} {special['au_value']}"),
                    (change, f"get {id_} {special['au_value']}"), (change, f"label {id_} {special['display']}")]
        a, _ = host_run(out, work / "factory-only-roundtrip", drive, commands)
        b, _ = host_run(out, work / "factory-only-off", drive, commands[:2])
        rows["Factory position recall"] = dict(ok=bool(np.array_equal(a[:change], b[:change]) and
                                                       np.any(a[change:] != b[change:])), word=special["word"])
    return dict(ok=all(r["ok"] for r in rows.values()), controls=rows)


def bass_cycle(out, work, p, program, maps):
    alg, index = 103, 3
    id_ = IDS[alg, index]
    factory = p["words"][index]
    change = 85 * BLOCK
    after_jump = change + 112 * BLOCK
    sweep = after_jump + 120 * BLOCK
    last = len(maps[alg][index])-1
    sweep_words = [*range(1, last+1), *range(last-1, -1, -1)]
    moves = [(sweep + i*48*BLOCK, w) for i, w in enumerate(sweep_words)]
    after_sweep = moves[-1][0] + 112 * BLOCK
    restore = after_sweep + 114 * BLOCK
    total = restore + 180 * BLOCK

    def readback(frame, word):
        return [(frame, f"get {id_} {value(alg, index, word, maps)}"),
                (frame, f"label {id_} {maps[alg][index][word]}")]

    commands = [(0, f"program {program}"), (0, f"present {p['number']}"), *readback(0, factory),
                (change, f"set {id_} {value(alg, index, 0, maps)}"), *readback(change, 0)]
    for frame, word in [*moves, (restore, factory)]:
        commands.extend([(frame, f"schedule-edit {id_} 37 {value(alg, index, word, maps)}"),
                         *readback(frame + BLOCK, word)])
    commands.append((restore + BLOCK, f"present {p['number']}"))
    quiet, _ = host_run(out, work / "no-fresh-hits", audio(total, [HIT]), commands)
    wet, _ = host_run(out, work / "fresh-hits", audio(total, [HIT, after_jump, after_sweep]), commands)
    fresh_wet = []
    for hit, end in [(after_jump, sweep), (after_sweep, restore)]:
        tail = slice(hit + len(burst()), end)
        fresh_wet.append(np.max(np.abs(wet[tail] - quiet[tail]), axis=0).tolist())
    ongoing = np.max(np.abs(quiet[change + BLOCK:change + 41 * BLOCK]), axis=0).tolist()
    same = bool(np.array_equal(wet[:after_jump], quiet[:after_jump]))
    clips = int(np.sum((wet <= -131072) | (wet >= 131071)))
    if p["slot"] in ("11.1", "12.5"):
        wav(out/"audition"/f"{p['slot']}-bass-cycle.wav", wet)
    return dict(ok=same and min(ongoing)>4 and min(map(min, fresh_wet))>4 and not clips,
                starting_label=maps[alg][index][factory], edit_count=len(moves)+2,
                first_edit_frame=change, measured_frames=total,
                surviving_tail_codes=ongoing, new_wet_after_jump_and_sweep=fresh_wet,
                identical_before_fresh_hit=same, clipped=clips)


def preserved(out, catalogue, prior):
    previous = json.loads((prior / "catalog.json").read_text())
    rows = {"program_positions": [(p["slot"], p["number"]) for p in previous] ==
                                   [(p["slot"], p["number"]) for p in catalogue[:len(previous)]]}
    drive = audio(375 * BLOCK, [HIT])
    with tempfile.TemporaryDirectory(dir=out, prefix="check-previous-") as directory:
        work = Path(directory)
        for i, p in enumerate(previous):
            cmds = [(0, f"program {i}"), (0, f"present {p['number']}")]
            before, _ = host_run(prior, work / "before", drive, cmds)
            inactive = 104 if p["algorithm"] == 103 else 103
            after, _ = host_run(out, work / "after", drive, cmds + [(0, f"hidden {IDS[inactive, 2]}")])
            rows[p["slot"]] = bool(np.array_equal(before, after))
    (out / f"previous-{prior.name.removeprefix('program-')}-pcm.json").write_text(json.dumps(rows, indent=2) + "\n")
    print(f"{sum(rows.values())}/{len(rows)} previous-program checks", flush=True)
    return int(not all(rows.values()))


def long_decay(out, work, p, program, maps, dependent):
    alg, words = p["algorithm"], p["words"].copy()
    words[0] = len(maps[alg][0]) - 1
    at, hit = 140 * BLOCK, 240 * BLOCK
    drive = audio(4800 * BLOCK, [hit])
    prefix = [(0, f"program {program}"), (0, f"set {IDS[alg, 0]} {words[0]}")]
    rt = IDS[alg, 2]
    maximum = words.copy()
    maximum[2] = 63
    longest = display(alg, 2, maximum, maps, dependent)
    stock, _ = host_run(out, work / "factory-rt", drive, prefix)
    held, _ = host_run(out, work / "long-rt", drive,
                        prefix + [(at, f"set {rt} 63"), (at, f"label {rt} {longest}"), (at, "tail-at-least 120")])
    powers = {}
    for name, a in (("factory", stock), ("long", held)):
        t, power = bands(a[hit+len(burst()):])
        powers[name] = {}
        for sec in (2, 4, 8, 12, 16, 20):
            measured = float(power["oct1k"][(t >= sec) & (t < sec+1)].mean())
            powers[name][sec] = float(10*np.log10(measured)) if measured > 0 else None
    late = powers["long"]
    rise = [late[s] - powers["factory"][s] for s in (4, 8) if late[s] is not None and powers["factory"][s] is not None]
    wave_path = out / "audition" / f"{p['slot']}-long-rt.wav"
    wav(wave_path, held)
    clipped = int(np.sum((held <= -131072) | (held >= 131071)))
    ok = (not clipped and all(late[s] is not None for s in (4, 8, 20)) and late[8] > -95 and
          late[20] < late[4] and (not rise or min(rise) > 10))
    return dict(ok=ok, waveform=str(wave_path), nominal_larc=longest,
                stock_larc=display(alg, 2, words, maps, dependent), oct1k_dbfs=powers, clipped=clipped)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path, default=CANDIDATE)
    parser.add_argument("--slots", nargs="*")
    parser.add_argument("--previous", type=Path, default=OUT / "program-1.5.2",
                        help="Reference AU directory for --preserved")
    modes = parser.add_mutually_exclusive_group()
    modes.add_argument("--size", action="store_true")
    modes.add_argument("--controls", action="store_true")
    modes.add_argument("--preserved", action="store_true")
    modes.add_argument("--long", action="store_true")
    modes.add_argument("--bass-cycle", action="store_true")
    args = parser.parse_args()
    out = args.out.resolve()
    maps, dependent = load_displays()
    catalogue = json.loads((out / "catalog.json").read_text())
    if args.preserved:
        return preserved(out, catalogue, args.previous.resolve())
    (out / "audition").mkdir(exist_ok=True)
    rows = {}
    variant = "size" if args.size else "controls" if args.controls else "long" if args.long else "bass-cycle" if args.bass_cycle else "factory"
    report = out / f"extended-{variant}.json"
    if not args.slots and variant in ("controls", "long"):
        args.slots = [slot for slot, _ in EXTENDED_MAPS.values()]
    for program, p in enumerate(catalogue):
        alg, slot = p["algorithm"], p["slot"]
        if alg not in EXTENDED_MAPS or (args.slots and slot not in args.slots) or (args.size and 0 not in p["faders"]):
            continue
        if args.bass_cycle and alg != 103:
            continue
        with tempfile.TemporaryDirectory(dir=out, prefix=f"check-{slot}-") as directory:
            work = Path(directory)
            try:
                if args.size:
                    row = size_cycle(out, work, p, program, maps, dependent)
                elif args.controls:
                    row = live_controls(out, work, p, program, maps, dependent)
                elif args.long:
                    row = long_decay(out, work, p, program, maps, dependent)
                elif args.bass_cycle:
                    row = bass_cycle(out, work, p, program, maps)
                else:
                    row = stock(out, work, p, program, catalogue, maps, dependent)
            except (RuntimeError, ValueError) as error:
                row = dict(ok=False, error=str(error))
        rows[slot] = row
        report.write_text(json.dumps(rows, indent=2, allow_nan=False) + "\n")
        print(slot, row["ok"], row.get("error", ""), flush=True)
    return int(not rows or any(not row["ok"] for row in rows.values()))


if __name__ == "__main__":
    raise SystemExit(main())
