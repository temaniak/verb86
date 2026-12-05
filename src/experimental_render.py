"""Opt-in 48 kHz WAV render through original WCS and experimental PROM/ARU models."""

import argparse
from hashlib import sha256
import json
from pathlib import Path
import wave

from .double_delay import RENDER_FRAMES, SAMPLE_RATE, STIMULI
from .experimental_aru import AruUnit, SIGN_BIT, UnresolvedArithmetic, compile_aru, signed_code
from .experimental_prom import VARIANTS, build_proms, candidate_seed, write_provenance
from .hsp import DabPath, HspBoard, WetBus, bus_slots, decode_wcs
from .prom_analysis import ROOT, diagnostic_programs

DIAGNOSTIC_VECTORS = {
    "Zero Delay": ((0xaaaa40, 0xaaaa40), (0x555580, 0x555580)),
    "xAA": ((0xa5a540, 0xc3ff80), (0x5a5a80, 0x3c0000)),
    "x55": ((0xa5a540, 0xe1ffc0), (0x5a5a80, 0x1e0000)),
    "MMU and Full Delay": ((0xaaaa40, 0xd55500), (0x555580, 0x2aaac0)),
}
COMPARE_FRAMES = 4_200


def compile_board(programs, tables, **seed):
    compiled = []
    for slave, program in enumerate(programs):
        try:
            compiled.append(compile_aru(program, tables, **(seed or candidate_seed(program))))
        except UnresolvedArithmetic as error:
            raise UnresolvedArithmetic(f"HSP{slave}: {error}") from error
    return tuple(compiled)


def render_pcm(compiled, impulse, frames):
    board = HspBoard(tuple(page.words for page in compiled), aru_units=tuple(map(AruUnit, compiled)))
    return tuple(
        tuple(map(signed_code, board.frame(impulse if frame == 0 else (0, 0))))
        for frame in range(frames)
    )


def pcm24(samples):
    return b"".join((sample << 6).to_bytes(3, "little", signed=True)
                    for pair in samples for sample in pair)


def write_wave(path, payload):
    with wave.open(str(path), "wb") as output:
        output.setparams((2, 3, SAMPLE_RATE, 0, "NONE", "not compressed"))
        output.writeframes(payload)


def check_diagnostic_vectors(diagnostics, tables, **seed):
    results = {}
    for name, vectors in DIAGNOSTIC_VECTORS.items():
        program = diagnostics[name]
        compiled = compile_aru(program, tables, **seed)
        slots = bus_slots(program)
        delay_test = name == "MMU and Full Delay"
        results[name] = []
        for vector, expected in vectors:
            wet = WetBus()
            wet.xreg_in = vector >> 6
            dab = DabPath(0, wet)
            aru = AruUnit(compiled)
            for _ in range(2):
                for pc, op in enumerate(slots):
                    aru.cycle(pc, op, dab)
                dab.dam.end_sample()
            # The full diagnostic reads the old address contents before the write.
            # Check its newly written product at the DAM boundary, before the ring wraps.
            actual = (dab.dam.read(1) if delay_test else wet.xreg_out) << 6
            results[name].append({"input": f"{vector:06x}", "actual": f"{actual:06x}",
                                  "expected": f"{expected:06x}", "matched": actual == expected,
                                  "boundary": "DAM write" if delay_test else "XREG output"})
    return results


def describe_pcm(samples):
    channels = {}
    for channel, values in zip(("L", "R"), zip(*samples)):
        nonzero = [(i, value) for i, value in enumerate(values) if value]
        channels[channel] = {
            "first_nonzero": nonzero[0][0] if nonzero else None,
            "peak": max((abs(value) for _, value in nonzero), default=0),
            "clipped": sum(value in (-SIGN_BIT, SIGN_BIT - 1) for _, value in nonzero),
            "first_samples_at_least_32": [(i, value) for i, value in nonzero if abs(value) >= 32][:24],
        }
    return channels


def compare_variants(diagnostics, programs, baseline, **seed):
    reference = baseline[:COMPARE_FRAMES]
    results = {}
    for variant in VARIANTS:
        tables = build_proms(diagnostics, variant)
        compiled = compile_board(programs, tables, **seed)
        actual = render_pcm(compiled, (0x10000, 0), len(reference))
        changed = [i for i, (a, b) in enumerate(zip(reference, actual)) if a != b]
        results[variant] = {"channels": describe_pcm(actual), "changed_frames": len(changed),
                            "first_changed": changed[0] if changed else None,
                            "diagnostics": check_diagnostic_vectors(diagnostics, tables, **seed)}
    return results


def render_experiment(trace, output, variant, control_dump, coefficient_dump, compare, **seed):
    trace = trace.resolve()
    diagnostics = diagnostic_programs(ROOT / "roms" / "480L-v410.zip")
    tables = build_proms(diagnostics, variant, control_dump=control_dump, coefficient_dump=coefficient_dump)
    stock, edited = (
        tuple((trace / f"hsp{slave}{suffix}.wcs").read_bytes() for slave in range(2))
        for suffix in ("", "-delay")
    )
    programs = tuple(map(decode_wcs, stock))
    shifted = tuple(map(decode_wcs, edited))
    compiled = compile_board(programs, tables, **seed)
    compiled_shifted = compile_board(shifted, tables, **seed)
    diagnostic_results = check_diagnostic_vectors(diagnostics, tables, **seed)
    if not all(vector["matched"] for cases in diagnostic_results.values() for vector in cases):
        raise UnresolvedArithmetic("The numerical diagnostic vectors disagree with this profile")

    samples = {}
    for name, impulse in STIMULI:
        samples[name] = render_pcm(compiled, impulse, RENDER_FRAMES)
    for channel, name in enumerate(("left impulse", "right impulse")):
        if not any(frame[channel] for frame in samples[name]):
            raise UnresolvedArithmetic(f"No main-channel response to {name} with profile {variant}")
    for name, impulse in STIMULI[2:]:
        samples[f"delay-1-l-changed {name}"] = render_pcm(compiled_shifted, impulse, RENDER_FRAMES)
    repeat = render_pcm(compiled, STIMULI[1][1], RENDER_FRAMES)
    if any(left or right for left, right in samples["silence"]) or samples["stereo impulse"] != repeat:
        raise UnresolvedArithmetic("Silence or repeatability check failed")
    waveforms = {name.replace(" ", "-"): pcm24(data) for name, data in samples.items()}
    report = {
        "experimental": True, "variant": variant, "sample_rate": SAMPLE_RATE, "frames": RENDER_FRAMES,
        "initial_prom_state": seed, "trace_directory": str(trace),
        "stock_wcs_sha256": [sha256(blob).hexdigest() for blob in stock],
        "edited_wcs_sha256": [sha256(blob).hexdigest() for blob in edited],
        "diagnostics": diagnostic_results,
        "stock_stereo_repeat_equal": True,
        "renders": {
            name.replace(" ", "-"): {"channels": describe_pcm(data),
                                      "pcm_sha256": sha256(waveforms[name.replace(" ", "-")]).hexdigest()}
            for name, data in samples.items()
        },
    }
    if compare:
        report["variant_comparison"] = compare_variants(diagnostics, programs, samples["left impulse"], **seed)
        report["variant_comparison_frames"] = COMPARE_FRAMES

    used = tuple(set().union(*(p.prom_rows[i] for p in compiled + compiled_shifted)) for i in range(2))
    output.mkdir(parents=True, exist_ok=True)
    write_provenance(output / "prom-provenance.csv", tables, used)
    (output / "report.json").write_text(json.dumps(report, indent=2) + "\n")
    for name, payload in waveforms.items():
        write_wave(output / f"experimental-{name}.wav", payload)
    return report


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("trace_directory", type=Path, help="Output from tools/run_preset.sh 1 32")
    parser.add_argument("--output", type=Path, help="Local directory for the labeled WAVs and report")
    parser.add_argument("--variant", choices=VARIANTS, default="baseline")
    parser.add_argument("--compare-variants", action="store_true", help="Compare the two disputed PROM groups")
    parser.add_argument("--control-prom", type=Path, help="Replace the candidate with a local 512-byte dump")
    parser.add_argument("--coefficient-prom", type=Path, help="Replace the candidate with a local 512-byte dump")
    parser.add_argument("--initial-st", type=int, choices=range(8), default=0)
    parser.add_argument("--initial-sc", type=int, choices=(0, 1), default=0)
    args = parser.parse_args(argv)
    if args.compare_variants and (args.variant != "baseline" or args.control_prom or args.coefficient_prom):
        parser.error("--compare-variants requires the built-in baseline profile")
    output = args.output or args.trace_directory / f"experimental-{args.variant}"
    try:
        render_experiment(args.trace_directory, output, args.variant,
                          args.control_prom.read_bytes() if args.control_prom else None,
                          args.coefficient_prom.read_bytes() if args.coefficient_prom else None,
                          args.compare_variants, state=args.initial_st, sc_latch_n=args.initial_sc)
    except (UnresolvedArithmetic, ValueError, OSError) as error:
        parser.exit(2, f"Experimental render blocked: {error}\n")
    print(output.resolve())
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
