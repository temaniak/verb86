"""Verify prepared arm64 V4.10 against JVM and measure serial block deadlines."""

import argparse
import csv
import json
from pathlib import Path

from src.experimental_render import pcm24, write_wave
from src.live_engine import SAMPLE_RATE, load_wave, render as render_jvm, summarize_latency
from src.native_controller import LIBRARY, latency_report, render
from tools.verify_live_engine import compare_run


EDITS = ((2079, 4, 24), (2116, 4, 12), (12001, 4, 36), (22275, 4, 18), (35573, 4, 12))


def stimulus():
    impulses = {0: (0x8000, 0x4000), 7303: (0x9000, -0x5000), 16000: (0x6000, 0x4000),
                26009: (-0x5000, 0x9800), 40007: (0x8000, 0x4800)}
    return tuple(impulses.get(frame, (0, 0)) for frame in range(48_000))


def rows(path):
    return json.loads((path / "block-times.json").read_text())


def nominal_jvm_latency(path, block_size):
    groups = {}
    for row in rows(path):
        frame = row["frame"] // block_size * block_size
        group = groups.setdefault(frame, {"frames": 0, "seconds": 0.0, "automation": False})
        group["frames"] += row["frames"]
        group["seconds"] += row["seconds"]
        group["automation"] |= row["automation"]
    return latency_report(groups.values(), block_size)


def require_automation(path):
    with (path / "live-bus.csv").open() as source:
        bus = list(csv.DictReader(source))
    for kind in ("parameter_start", "parameter_done"):
        values = tuple(int(row["bytes"], 16) for row in bus if row["kind"] == kind)
        if values != tuple(value for _, _, value in EDITS):
            raise RuntimeError(f"Original parameter handler did not complete all edits in {path}")
    offsets = {int(row["zclk"]) // 80 for row in bus if row["kind"] == "parameter_start"}
    if len(offsets) != len(EDITS) or min(offsets) != EDITS[0][0]:
        raise RuntimeError(f"Parameter start frames are inconsistent in {path}")


def combined(reports, block_size):
    full, warmed = [], []
    for run in reports:
        selected = [row for row in rows(run) if row["frames"] == block_size]
        full.extend(selected)
        warmed.extend(selected[8:])
    budget = block_size / SAMPLE_RATE
    result = {
        "all": summarize_latency([row["seconds"] for row in full], budget),
        "after_warmup": summarize_latency([row["seconds"] for row in warmed], budget),
        "automation": summarize_latency([row["seconds"] for row in warmed if row["automation"]], budget),
    }
    if warmed and "scheduled_seconds" in warmed[0]:
        result["paced_schedule"] = summarize_latency([row["scheduled_seconds"] for row in warmed], budget)
    if warmed and "cpu_seconds" in warmed[0]:
        result["thread_cpu"] = summarize_latency([row["cpu_seconds"] for row in warmed], budget)
        result["automation_thread_cpu"] = summarize_latency(
            [row["cpu_seconds"] for row in warmed if row["automation"]], budget)
    return result


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("hall", type=Path)
    parser.add_argument("delay", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--repetitions", type=int, default=3)
    parser.add_argument("--unpaced", action="store_true")
    parser.add_argument("--reference", type=Path, help="Reuse an earlier JVM verification run")
    parser.add_argument("--library", type=Path, default=LIBRARY)
    args = parser.parse_args(argv)
    if args.repetitions < 1:
        parser.error("Repetitions must be positive")
    args.output.mkdir(parents=True, exist_ok=True)
    old = Path("analysis/local/native-v410/final")
    inputs = Path("analysis/local/live-v410")
    for name, program, path in (("silence", args.hall, "input-silence.wav"), ("delay", args.delay, "input-delay.wav")):
        output = args.output / name
        render(program, load_wave(inputs / path), output, library=args.library)
        compare_run(output, old / name)
        print(f"{name}: PCM, PROM, bus and CPU state matched", flush=True)

    repeated = stimulus()
    write_wave(args.output / "input-repeated.wav", pcm24(repeated))
    stock = load_wave(inputs / "input-stereo.wav")
    results = []
    for size in (128, 256):
        reference = (args.reference or args.output) / f"jvm-repeated-{size}"
        if not args.reference:
            render_jvm("1.1", repeated, reference, edits=EDITS, profile=True,
                       hsp="native", cpu="cached", block_size=size)
        output_paths = {"stock": [], "automation": []}
        for repetition in range(1, args.repetitions + 1):
            for kind, samples, edits, expected in (("stock", stock, (), old / "stereo"),
                                                   ("automation", repeated, EDITS, reference)):
                output = args.output / f"{kind}-{size}-{repetition}"
                render(args.hall, samples, output, edits=edits, block_size=size, paced=not args.unpaced,
                       library=args.library)
                compare_run(output, expected)
                if kind == "automation":
                    require_automation(output)
                output_paths[kind].append(output)
                print(f"{kind}, {size}, pass {repetition}: PCM, PROM, bus and CPU state matched", flush=True)
        results.append({"block_size": size, "jvm_automation": nominal_jvm_latency(reference, size),
                        **{kind: combined(paths, size) for kind, paths in output_paths.items()}})
    (args.output / "benchmarks.json").write_text(json.dumps({
        "sample_rate": SAMPLE_RATE, "repetitions": args.repetitions, "paced": not args.unpaced,
        "parameter_edits": EDITS, "results": results,
    }, indent=2) + "\n")


if __name__ == "__main__":
    main()
