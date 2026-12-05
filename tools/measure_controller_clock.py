"""Compare controller builds under native 48 kHz pacing, with a separate QoS diagnostic."""

import argparse
import ctypes as ct
from hashlib import sha256
import json
import os
from pathlib import Path
from time import perf_counter

from src.experimental_prom import build_proms
from src.experimental_render import pcm24
from src.factory_smoke import load_diagnostics
from src.live_engine import SAMPLE_RATE, load_wave, summarize_latency
from src.native_controller import Edit, Metrics, NativeController
from tools.verify_live_engine import compare_capture
from tools.verify_native_controller import EDITS, stimulus

POLICIES = ("default", "interactive", "time-constraint")


class Block(ct.Structure):
    _fields_ = [(name, ct.c_uint64) for name in ("wall", "cpu", "wake", "scheduled")]
    _fields_.append(("core", Metrics))


def load_clock(path):
    function = ct.CDLL(str(path)).lex480_clock_run
    function.restype = ct.c_int
    function.argtypes = (
        ct.c_void_p, ct.c_void_p, ct.POINTER(ct.c_uint32), ct.c_uint, ct.POINTER(Edit), ct.c_uint,
        ct.POINTER(ct.c_int32), ct.c_uint, ct.c_uint, ct.POINTER(Block),
    )
    return function


def run(clock, prepared, library, inputs, edit_list, size, policy, expected, output):
    output.mkdir(parents=True, exist_ok=True)
    began = perf_counter()
    engine = NativeController(prepared, build_proms(load_diagnostics()), library=library)
    startup = perf_counter() - began
    input_codes = (ct.c_uint32 * (2 * len(inputs)))(*(value & 0x3ffff for pair in inputs for value in pair))
    result = (ct.c_int32 * (2 * (len(inputs) + 1)))()
    edits = (Edit * len(edit_list))(*(Edit(*entry) for entry in edit_list))
    timings = (Block * ((len(inputs) + size - 1) // size))()
    start_load = os.getloadavg()
    status = clock(ct.cast(engine.lib.lex480_controller_render, ct.c_void_p), engine.board, input_codes, len(inputs),
                   edits, len(edits), result, size, POLICIES.index(policy), timings)
    end_load = os.getloadavg()
    if status != len(inputs):
        error = engine.lib.lex480_controller_error(engine.board).decode()
        raise RuntimeError(f"Native clock returned {status} for {output.name}: {error}")
    pcm = sha256(pcm24(zip(result[:2 * status:2], result[1:2 * status:2]))).hexdigest()
    expected_report = json.loads((expected / "report.json").read_text())
    if pcm != expected_report["pcm_sha256"]:
        raise ValueError(f"{output.name}: native clock PCM differs from the reference")
    engine.save_state(output)
    for name in ("live-cpu-state.tsv", "live-host-state.tsv"):
        compare_capture(output / name, Path(expected_report["firmware_capture"]) / name)
    rows = []
    for i, block in enumerate(timings):
        row = {name: getattr(block, name) / 1e9 for name in ("wall", "cpu", "wake", "scheduled")}
        row.update(frame=i * size, frames=min(size, len(inputs) - i * size), automation=block.core.automation,
                   host_wall=block.core.host_ns / 1e9, host_cpu=block.core.host_cpu_ns / 1e9,
                   host_instructions=block.core.host_instructions,
                   host_specialized=block.core.host_specialized_instructions,
                   z80_instructions=block.core.z80_instructions, z80_specialized=block.core.z80_specialized_instructions,
                   z80_wall=block.core.z80_ns / 1e9, hsp_wall=block.core.hsp_ns / 1e9)
        rows.append(row)
    (output / "blocks.json").write_text(json.dumps(rows, indent=2) + "\n")
    (output / "report.json").write_text(json.dumps({
        "size": size, "pcm_sha256": pcm, "startup_s": startup, "load_before": start_load, "load_after": end_load,
        "policy": policy, "library": str(library),
        "binary_sha256": sha256(library.read_bytes()).hexdigest(),
    }, indent=2) + "\n")
    return [row for row in rows[8:] if row["frames"] == size]


def summary(rows, size):
    budget = size / SAMPLE_RATE
    result = {key: summarize_latency([row[key] for row in rows], budget)
              for key in ("wall", "cpu", "wake", "scheduled", "host_cpu", "host_wall")}
    result["retired"] = sum(row["host_instructions"] for row in rows)
    result["specialized"] = sum(row["host_specialized"] for row in rows)
    result["z80_retired"] = sum(row["z80_instructions"] for row in rows)
    result["z80_specialized"] = sum(row["z80_specialized"] for row in rows)
    return result


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("preparation", type=Path)
    parser.add_argument("clock", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--baseline", type=Path)
    parser.add_argument("--candidate", type=Path, required=True)
    parser.add_argument("--policy", choices=POLICIES, action="append")
    parser.add_argument("--repeats", type=int, default=3)
    args = parser.parse_args(argv)
    if args.repeats < 1:
        parser.error("Repetitions must be positive")
    prepared = json.loads(args.preparation.read_text())["prepared"]
    libs = {"candidate": args.candidate}
    if args.baseline:
        libs["baseline"] = args.baseline
    clock = load_clock(args.clock)
    stock = load_wave(Path("analysis/local/live-v410/input-stereo.wav"))
    repeated = stimulus()
    reference = Path("analysis/local/native-controller-v410")
    results = []
    for policy in args.policy or ("default", "interactive"):
        for size in (128, 256):
            streams = {"stock": (stock, (), Path("analysis/local/native-v410/final/stereo")),
                       "automation": (repeated, EDITS, reference / f"verification/jvm-repeated-{size}")}
            collected = {(build, kind): [] for build in libs for kind in streams}
            for attempt in range(args.repeats):
                order = list(libs) if not attempt % 2 else list(reversed(libs))
                for build in order:
                    for kind, (samples, edits, expected) in streams.items():
                        output = args.output / f"{policy}-{size}-{build}-{kind}-{attempt + 1}"
                        rows = run(clock, prepared, libs[build], samples, edits, size, policy, expected, output)
                        collected[build, kind].extend(rows)
                        print(f"{output.name}: PCM and final CPU state matched", flush=True)
            for (build, kind), rows in collected.items():
                item = {"policy": policy, "size": size, "build": build, "stream": kind,
                        "steady": summary(rows, size)}
                if kind == "automation":
                    item["while_editing"] = summary([row for row in rows if row["automation"]], size)
                results.append(item)
            (args.output / "summary.json").write_text(json.dumps(results, indent=2) + "\n")


if __name__ == "__main__":
    main()
