"""Compare Large Hall WCS trace replay with a fixed copy of the same original program."""

import argparse
from dataclasses import dataclass
from hashlib import sha256
import json
from pathlib import Path

from .double_delay import SAMPLE_RATE
from .experimental_aru import UnresolvedArithmetic
from .experimental_prom import build_proms, write_provenance
from .experimental_render import compile_board, pcm24, render_pcm, write_wave
from .large_hall import all_pass_vectors, describe_decay
from .prom_analysis import ROOT, diagnostic_programs
from .wcs_replay import WcsTimeline, read_timeline, render_timeline


@dataclass(frozen=True)
class CaptureCase:
    name: str
    frames: int
    first_irq: int
    impulse: tuple
    timeline: WcsTimeline
    lagged: WcsTimeline
    trace: Path


def load_cases(trace):
    for line in (trace / "runtime-plan.txt").read_text().splitlines():
        if not line.strip() or line.startswith("#"):
            continue
        name, setting, length, first_irq, left, right = line.split()
        suffix = "" if setting == "stock" else "-delay"
        initial = tuple((trace / f"hsp{i}{suffix}-settled.wcs").read_bytes() for i in range(2))
        end = tuple((trace / f"{name}-hsp{i}-end.wcs").read_bytes() for i in range(2))
        runtime = trace / f"{name}-runtime.csv"
        timeline = read_timeline(runtime, initial, end, int(length))
        lag = read_timeline(runtime, initial, end, int(length), write_delay=1)
        impulse = (int(left, 0) << 9, int(right, 0) << 9)
        yield CaptureCase(name, int(length), int(first_irq), impulse, timeline, lag, runtime)


def compare_audio(static, dynamic):
    channels = {}
    for channel, reference, observed in zip(("L", "R"), zip(*static), zip(*dynamic)):
        delta = [candidate - previous for previous, candidate in zip(reference, observed)]
        changed = [i for i, value in enumerate(delta) if value]
        channels[channel] = {"first_changed": changed[0] if changed else None,
                             "changed_frames": len(changed), "peak_difference": max(map(abs, delta))}
    return channels


def fetch_sensitivity(timeline, lag, frames):
    """Count differing fetched frames if a native write lands one ZCLK later."""
    left, right = timeline.initial, lag.initial
    previous = changed = 0
    for frame in sorted(timeline.transitions.keys() | lag.transitions.keys() | {frames}):
        if left != right:
            changed += frame - previous
        left = timeline.transitions.get(frame, left)
        right = lag.transitions.get(frame, right)
        previous = frame
    return changed


def render(trace, output):
    trace = trace.resolve()
    cases = tuple(load_cases(trace))
    diagnostics = diagnostic_programs(ROOT / "roms" / "480L-v410.zip")
    all_pass = diagnostics["All Pass"]
    pages = tuple(dict.fromkeys(program for case in cases for program in case.timeline.programs))
    tables = build_proms(diagnostics, extension_programs=(*pages, all_pass))
    references = all_pass_vectors(all_pass, tables)
    if tuple(value[:4] for value in references.values()) != ("a571", "5a8e"):
        raise UnresolvedArithmetic("The original All Pass diagnostic mismatched at XREG")

    output.mkdir(parents=True, exist_ok=True)
    used = (set(), set())
    report = {"preset": "1.1 Large Hall", "experimental": True, "sample_rate": SAMPLE_RATE,
              "trace_directory": str(trace), "all_pass_xreg": references, "renders": {}}
    for case in cases:
        compiled = compile_board(case.timeline.initial, tables)
        static = render_pcm(compiled, case.impulse, case.frames)
        dynamic, addresses = render_timeline(case.timeline, tables, case.impulse, case.frames)
        for rows, candidate in zip(used, addresses):
            rows.update(candidate)
        variants = {}
        for kind, samples in (("static", static), ("dynamic", dynamic)):
            pcm = pcm24(samples)
            write_wave(output / f"{kind}-{case.name}.wav", pcm)
            variants[kind] = {"channels": describe_decay(samples), "pcm_sha256": sha256(pcm).hexdigest()}
        report["renders"][case.name] = {
            "frames": case.frames, "first_duart_irq_zclk": case.first_irq, "impulse_code": case.impulse,
            "native_trace_sha256": sha256(case.trace.read_bytes()).hexdigest(),
            "native_events": case.timeline.events,
            "one_zclk_later_differs_in_frames": fetch_sensitivity(case.timeline, case.lagged, case.frames),
            "difference": compare_audio(static, dynamic),
            **variants,
        }
    if {"stereo-impulse", "predelay-edited-stereo-impulse"} <= report["renders"].keys():
        stock, edited = (report["renders"][name]["dynamic"]["channels"] for name in
                         ("stereo-impulse", "predelay-edited-stereo-impulse"))
        if any(data["first_nonzero"] is None for pair in (stock, edited) for data in pair.values()):
            raise UnresolvedArithmetic("The original Pre-Delay comparison needs a signal in both channels")
        report["dynamic_predelay_shift_frames"] = {
            channel: edited[channel]["first_nonzero"] - stock[channel]["first_nonzero"] for channel in ("L", "R")
        }
    write_provenance(output / "prom-provenance.csv", tables, used)
    (output / "report.json").write_text(json.dumps(report, indent=2) + "\n")
    return report


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("trace_directory", type=Path)
    parser.add_argument("--output", type=Path)
    args = parser.parse_args(argv)
    output = args.output or args.trace_directory / "experimental-runtime-hall"
    try:
        render(args.trace_directory, output)
    except (OSError, ValueError, UnresolvedArithmetic) as error:
        parser.exit(2, f"Runtime replay blocked: {error}\n")
    print(output.resolve())
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
