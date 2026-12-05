"""Render the original Large Hall 1.1 WCS after native Z80 settling."""

import argparse
from hashlib import sha256
import json
from pathlib import Path

from .double_delay import SAMPLE_RATE
from .experimental_aru import AruUnit, UnresolvedArithmetic, compile_aru
from .experimental_prom import build_proms, candidate_seed, write_provenance
from .experimental_render import compile_board, describe_pcm, pcm24, render_pcm, write_wave
from .hsp import DabPath, WetBus, bus_slots, decode_wcs
from .prom_analysis import ROOT, diagnostic_programs

HALL_FRAMES = SAMPLE_RATE * 2
PARAMETER_CHECK_FRAMES = 16_000
INPUT_CODE = 0x8000


def load_settled(trace, suffix):
    raw = tuple((trace / f"hsp{i}{suffix}-settled.wcs").read_bytes() for i in range(2))
    return tuple(map(decode_wcs, raw)), [sha256(page).hexdigest() for page in raw]


def all_pass_vectors(page, tables):
    slots = bus_slots(page)
    compiled = compile_aru(page, tables)
    results = {}
    for vector in (0xa5a540, 0x5a5a80):
        wet = WetBus()
        wet.xreg_in = vector >> 6
        dab = DabPath(0, wet)
        aru = AruUnit(compiled)
        for _ in range(128):
            for pc, op in enumerate(slots):
                aru.cycle(pc, op, dab)
            dab.dam.end_sample()
        results[f"{vector:06x}"] = f"{wet.xreg_out << 6:06x}"
    return results


def describe_decay(frames):
    window = SAMPLE_RATE // 10
    result = describe_pcm(frames)
    for channel, values in zip(("L", "R"), zip(*frames)):
        chunks = [values[i:i + window] for i in range(0, len(values), window)]
        result[channel]["energy_per_100ms"] = [sum(v * v for v in chunk) for chunk in chunks]
        result[channel]["mean_per_100ms"] = [sum(chunk) / len(chunk) for chunk in chunks]
    return result


def render_hall(trace, output, *, control_dump=None, coefficient_dump=None):
    trace = trace.resolve()
    log = (trace / "preset.log").read_text()
    if "Factory 1.1 index=1, algorithm=2, status=4, slaves=2, mode=0" not in log:
        raise ValueError("The Ghidra trace must be the factory Large Hall on one HSP board")
    if log.count("same as pass 10=true") != 4:
        raise ValueError("Stock and edited WCS must match at both settled checkpoints")
    pages, stock_hash = load_settled(trace, "")
    edited, edited_hash = load_settled(trace, "-delay")
    diagnostics = diagnostic_programs(ROOT / "roms" / "480L-v410.zip")
    all_pass = diagnostics["All Pass"]
    tables = build_proms(diagnostics, control_dump=control_dump, coefficient_dump=coefficient_dump,
                         extension_programs=(*pages, *edited, all_pass))
    references = all_pass_vectors(all_pass, tables)
    if tuple(result[:4] for result in references.values()) != ("a571", "5a8e"):
        raise UnresolvedArithmetic("The original All Pass diagnostic mismatched at XREG")
    compiled = compile_board(pages, tables)
    changed = compile_board(edited, tables)

    stimuli = (("silence", (0, 0)), ("left-impulse", (INPUT_CODE, 0)), ("right-impulse", (0, INPUT_CODE)))
    frames = {name: render_pcm(compiled, impulse, HALL_FRAMES) for name, impulse in stimuli}
    frames["predelay-edited-left-impulse"] = render_pcm(changed, (INPUT_CODE, 0), PARAMETER_CHECK_FRAMES)
    if any(left or right for left, right in frames["silence"]):
        raise UnresolvedArithmetic("Large Hall produced nonzero silence")
    measurements = {name: describe_decay(pcm) for name, pcm in frames.items()}
    for name in ("left-impulse", "right-impulse"):
        for channel in measurements[name].values():
            energy = channel["energy_per_100ms"]
            if not channel["peak"] or channel["clipped"] or energy[-1] >= max(energy):
                raise UnresolvedArithmetic(f"Large Hall {name} has no bounded, decaying stereo response")
    step = []
    for channel in ("L", "R"):
        start = measurements["left-impulse"][channel]["first_nonzero"]
        edited_start = measurements["predelay-edited-left-impulse"][channel]["first_nonzero"]
        if edited_start is None or edited_start <= start:
            raise UnresolvedArithmetic(f"Pre-Delay did not delay the {channel} response")
        step.append(edited_start - start)
    report = {
        "experimental": True, "preset": "1.1 Large Hall", "sample_rate": SAMPLE_RATE,
        "wcs": "fixed snapshot after 128 native Z80 main-loop passes",
        "trace_directory": str(trace), "stock_wcs_sha256": stock_hash, "edited_wcs_sha256": edited_hash,
        "impulse_code": INPUT_CODE, "initial_prom_state": [candidate_seed(page) for page in pages],
        "control_dump_sha256": sha256(control_dump).hexdigest() if control_dump is not None else None,
        "coefficient_dump_sha256": sha256(coefficient_dump).hexdigest() if coefficient_dump is not None else None,
        "all_pass_xreg": references, "predelay_shift_frames": step,
        "renders": {},
    }
    output.mkdir(parents=True, exist_ok=True)
    used = tuple(set().union(*(p.prom_rows[i] for p in compiled + changed)) for i in range(2))
    write_provenance(output / "prom-provenance.csv", tables, used)
    for name, samples in frames.items():
        payload = pcm24(samples)
        write_wave(output / f"experimental-large-hall-{name}.wav", payload)
        report["renders"][name] = {"frames": len(samples), "channels": measurements[name],
                                  "pcm_sha256": sha256(payload).hexdigest()}
    (output / "report.json").write_text(json.dumps(report, indent=2) + "\n")
    return report


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("trace_directory", type=Path, help="Output from tools/run_preset.sh --preset 1.1 1 12")
    parser.add_argument("--output", type=Path, help="Local directory for the labeled WAVs and report")
    parser.add_argument("--control-prom", type=Path, help="Replace the candidate with a local 512-byte dump")
    parser.add_argument("--coefficient-prom", type=Path, help="Replace the candidate with a local 512-byte dump")
    args = parser.parse_args(argv)
    name = "experimental-large-hall"
    if args.control_prom or args.coefficient_prom:
        name += "-local-prom"
    output = args.output or args.trace_directory / name
    try:
        render_hall(args.trace_directory, output,
                    control_dump=args.control_prom.read_bytes() if args.control_prom else None,
                    coefficient_dump=args.coefficient_prom.read_bytes() if args.coefficient_prom else None)
    except (UnresolvedArithmetic, ValueError, OSError) as error:
        parser.exit(2, f"Large Hall render blocked: {error}\n")
    print(output.resolve())
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
