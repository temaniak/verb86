"""Audit the live AU's LARC readouts, grouping and program memory against local 4.10 captures."""
import argparse
import csv
import ctypes as ct
from hashlib import sha256
import json
from pathlib import Path
import subprocess

import numpy as np

from src.experimental_prom import build_proms
from src.experimental_render import pcm24, write_wave
from src.factory_smoke import load_diagnostics
from src.native_controller import NativeController
from tools.build_larc_scales import scales
from tools.verify_au_probe import SELECT_PROGRAM, render
from tools.verify_larc_controls import AU, BLOCK, DELAY, HALL, HIT, ROOT, RUN, SILENCE, au_input_value, host_event, native, signal


def read_rows(path):
    with path.open() as stream:
        return list(csv.DictReader(stream, delimiter="\t"))


def muted_delay(source, run):
    """Keep feedback and delay times at factory settings and shut all wet and dry levels."""
    bundle = run.resolve() / "candidate"
    binary = bundle / "Lexicon480LProbe.component/Contents/MacOS/Lexicon480LProbe"
    prepared = Path(json.loads((source / "delay-lines/report.json").read_text())["prepared"])
    frames = signal(65536)
    steps = [(2048 * (n + 1), idx, 0) for n, idx in enumerate((2, 3, 4, 5))]
    reference, done = native(prepared, binary, build_proms(load_diagnostics()), frames, steps)
    events = [(0, SELECT_PROGRAM, 1)] + [host_event(at, AU[1][idx], 0) for at, idx, _ in steps]
    samples, stats = render(bundle / "au-probe-smoke", binary, run / "state-audit", BLOCK,
                            "delay-all-levels-off", frames, events, allow_silence=True)
    if stats["host_route"] != "component-registration" or not np.array_equal(samples, reference):
        raise ValueError("Double Delay muted-level control disagrees with the original controller")
    return dict(dry="both factory CHAN OFF", wet="four CHAN OFF", factory_times_and_feedback=True,
                native_commands=done, native_samples_identical=True, au=stats)


def audit(source, run):
    output = run / "state-audit"
    output.mkdir(parents=True, exist_ok=True)
    bundle = run.resolve() / "candidate"
    binary = bundle / "Lexicon480LProbe.component/Contents/MacOS/Lexicon480LProbe"
    host = bundle / "au-probe-smoke"
    maps = source / "maps"
    dump = [scales(maps, alg) for alg in (2, 3)]
    groups = [read_rows(maps / f"layout-{alg}.tsv") for alg in (2, 3)]
    modes = {(int(r["dco"]), int(r["index"]), int(r["word"])): r["display"]
             for r in read_rows(run / "hall-decay-modes.tsv")}
    masters = read_rows(maps / "delay-master.tsv")
    stock = [{int(r["index"]): min(int(r["factory_word"]), int(r["positions"])-1)
              for r in group if int(r["index"]) in AU[b]} for b, group in enumerate(groups)]
    words = [dict(bank) for bank in stock]
    trials = (HALL, DELAY)
    if set(AU[0]) != set(HALL) or set(AU[1]) != set(DELAY):
        raise ValueError("A fader is missing its audio test")
    commands = []
    def add(*parts):
        commands.append("\t".join(map(str, parts)))
    def coordinate(b, idx, w):
        return au_input_value(b, idx, w, dump[b])
    def set_word(b, idx, w):
        add("set", AU[b][idx], coordinate(b, idx, w))
        words[b][idx] = w
    def display(b, idx, w):
        if b == 0 and idx in (2, 5):
            return modes[words[0][23], idx, w]
        if b == 1 and idx in (6, 7, 8, 9):
            tap = min(16363, w * (50 + words[1][20]) // 100)
            h = tap * 832 // 100
            return f"{h//100}.{h%100:02d} MS"
        return dump[b][idx][w]
    state_reads = 0
    def check_banks(program):
        nonlocal state_reads
        add("check", 1, program, ("Large Hall 1.1", "Double Delay 6.2")[program])
        for b in (0, 1):
            for idx, w in words[b].items():
                add("check", AU[b][idx], coordinate(b, idx, w), display(b, idx, w))
        state_reads += 45

    # Exercise every physical fader code at factory context and restore the
    # initial position before any DSP frame is processed.
    check_banks(0)
    positions = 0
    for b in (0, 1):
        for idx, id_ in AU[b].items():
            labels = dump[b][idx]
            add("bounds", id_, coordinate(b, idx, 0), coordinate(b, idx, len(labels)-1))
            for w, text in enumerate(labels):
                add("point", id_, coordinate(b, idx, w), text)
            set_word(b, idx, stock[b][idx])
            positions += len(labels)
    for (mode, idx, w), text in modes.items():
        if words[0][23] != mode: set_word(0, 23, mode)
        add("point", AU[0][idx], coordinate(0, idx, w), text)
    for idx in (23, 2, 5): set_word(0, idx, stock[0][idx])
    for row in masters:
        mst, idx, w = (int(row[k]) for k in ("master_word", "index", "word"))
        if words[1][20] != mst: set_word(1, 20, mst)
        add("point", AU[1][idx], coordinate(1, idx, w), row["display"])
    for idx in (20, 6, 7, 8, 9): set_word(1, idx, stock[1][idx])
    check_banks(0)

    proms = build_proms(load_diagnostics())
    preparations = [Path(json.loads((source / k / "report.json").read_text())["prepared"])
                    for k in ("hall-controls", "delay-lines")]
    engines = [NativeController(p, proms, library=binary) for p in preparations]
    for engine in engines:
        engine.lib.lex480_controller_clear_audio.argtypes = [ct.c_void_p]
        engine.lib.lex480_controller_clear_audio.restype = None
    first = [True, True]
    pending, expected = [[], []], {}
    active = 0
    def select(b):
        nonlocal active
        if b != active and not first[active]:
            engines[active].lib.lex480_controller_clear_audio(engines[active].board)
        active = b
        add("set", 1, b)
    def edit(b, idx, w):
        if words[b][idx] != w:
            pending[b].append((0, idx, w))
        set_word(b, idx, w)
    def play(count, capture=None):
        data = []
        if capture:
            add("render", count, (output / (capture+".pcm")).resolve())
        else:
            add("render", count)
        for at in range(0, count, BLOCK):
            inputs = [SILENCE] * BLOCK
            if capture and at == 0: inputs[32] = (0x10000, 0x8000)
            samples, _ = engines[active].process(inputs, pending[active])
            pending[active].clear()
            if first[active]: data.append(SILENCE)
            first[active] = False
            if capture: data.extend(samples)
        if capture:
            expected[capture] = np.asarray(data, dtype=np.int32)
    for b, bank in enumerate(trials):
        select(b)
        for idx, w in bank.items():
            edit(b, idx, w)
            play(3072)
        check_banks(b)
    # A write to the unselected program must survive, then reach the actual
    # firmware when that program is next selected.
    edit(0, 4, 18)
    play(BLOCK)
    check_banks(1)
    select(0)
    play(4096)
    edit(1, 12, 129)
    check_banks(0)
    play(49152, "returned-hall")
    select(1)
    play(4096)
    check_banks(1)
    play(49152, "returned-delay")
    select(0)
    play(BLOCK)
    check_banks(0)
    for high in (False, True):
        for b, name in enumerate(("hall", "delay")):
            select(b)
            for idx in AU[b]:
                edit(b, idx, len(dump[b][idx])-1 if high else 0)
                play(3072)
            check_banks(b)
            play(73728 if high else 16384, name + ("-maximum" if high else "-minimum"))
    plan = output / "larc-checks.tsv"
    plan.write_text("\n".join(commands)+"\n")
    result = subprocess.run([str(host), "--larc-audit", str(binary), str(plan)],
                            capture_output=True, text=True, timeout=60)
    if result.returncode:
        raise RuntimeError(result.stderr.strip() or f"AU audit returned {result.returncode}")
    if result.stdout.splitlines()[0] != "component-registration":
        raise RuntimeError("The audit requires process-local Core Audio registration")
    captures, endpoints = {}, {}
    for name, reference in expected.items():
        got = np.fromfile(output / (name+".pcm"), dtype=np.int32).reshape(-1, 2)
        if got.shape != reference.shape or not np.array_equal(got, reference):
            raise ValueError(f"{name}: AU did not reproduce both native DSP channels")
        returned = name.startswith("returned-")
        if returned and not np.all(np.any(got, axis=0)):
            raise ValueError(f"{name}: missing return impulse")
        data = pcm24(got.tolist())
        write_wave(output / (name+".wav"), data)
        bank = captures if returned else endpoints
        bank[name] = dict(frames=len(got), peak=np.abs(got).max(axis=0).tolist(),
                          pcm24_sha256=sha256(data).hexdigest(), native_samples_identical=True)

    # Factory early reflection 1 is off. Measure the possible difference but
    # require only agreement with the real handler while it is gated.
    frames = signal(32768)
    stock_audio, _ = native(preparations[0], binary, proms, frames, ())
    edited, done = native(preparations[0], binary, proms, frames, [(2048, 7, 28)])
    audio, info = render(host, binary, output, BLOCK, "hall-echo1-with-level-off", frames,
                         [host_event(2048, AU[0][7], 56)])
    if info["host_route"] != "component-registration" or not np.array_equal(audio, edited):
        raise ValueError("Time of muted early reflection differs from the original firmware")
    def first_after_hit(stereo):
        return [int(np.flatnonzero(stereo[HIT:, ch])[0]) for ch in (0, 1)]
    gated = dict(level="CHAN OFF", time_ms=56, factory_pcm_identical=bool(np.array_equal(edited, stock_audio)),
                 onset_factory=first_after_hit(stock_audio), onset_edited=first_after_hit(edited),
                 max_difference_from_factory=np.abs(edited-stock_audio).max(axis=0).tolist(),
                 native_edit_completed=done, au=info)
    state = dict(sample_rate=48000, block=BLOCK, host_route="component-registration", controls=44,
                 factory_positions=positions, hall_dco_positions=len(modes), delay_master_positions=len(masters),
                 state_readbacks=state_reads, host_result=result.stdout.strip(), returned=captures,
                 program_endpoints=endpoints, gated_echo=gated, muted_delay=muted_delay(source, run))
    (output / "report.json").write_text(json.dumps(state, indent=2)+"\n")
    print(json.dumps({k:v for k,v in state.items() if k not in ("returned","program_endpoints","gated_echo","muted_delay")},indent=2))
    print("Both returned programs match independent controllers; gated echo matches factory:", gated["factory_pcm_identical"])


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, default=ROOT)
    parser.add_argument("--run", type=Path, default=RUN)
    args = parser.parse_args()
    audit(args.root, args.run)
