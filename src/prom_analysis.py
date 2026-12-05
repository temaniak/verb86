"""Reproduce the PROM address audit and fit the observable service waveforms."""

import argparse
import csv
from dataclasses import dataclass
from pathlib import Path
from zipfile import ZipFile

from .hsp import (
    AruPromClock,
    CONTROL_PIN_MASK,
    CONTROL_SC_MASK,
    CONTROL_STATE_SHIFT,
    WCS_BYTES,
    aru_cycles,
    decode_wcs,
)

ROOT = Path(__file__).resolve().parents[1]
DIAGNOSTIC_PAGES = {
    "Zero Delay": 0x165b0,
    "xAA": 0x167ba,
    "x55": 0x169c4,
    "MMU and Full Delay": 0x16bce,
    "All Pass": 0x16dd8,
    "Peak Detector": 0x16fe2,
    "Two In Four Out": 0x171ec,
}

# Stable intervals spanning one tick before the first F change through the
# last interval of figures 5.1 and 5.2. DP/ rises at the start of interval 3.
# Only F0 and F2 transition in the pictures. F1 and CI0/ have no DC reference.
SCOPE_CONTROL = (0, 0x0e, 8, 8, 8, 8, 8, 0, 0, 0x0e, 8)
SCOPE_SC = (0, 1, 1, 1, 1, 1, 1, 1, 0, 1, 1)
SCOPE_DP = (0, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1)
SCOPE_F = {
    "xAA": (0, 1, 4, 0, 4, 0, 4, 0, 4, 5, 4),
    "x55": (0, 4, 0, 4, 0, 4, 0, 4, 4, 5, 4),
}
SCOPE_F_MASK = 0x05


def diagnostic_programs(archive_path):
    with ZipFile(archive_path) as archive:
        image = archive.read("480L_DIAG_27256")
    return {
        name: decode_wcs(image[address - 0x10000:address - 0x10000 + WCS_BYTES])
        for name, address in DIAGNOSTIC_PAGES.items()
    }


@dataclass(frozen=True)
class PromTables:
    control: bytes
    coefficient: bytes


@dataclass(frozen=True)
class ScopeFit:
    tables: PromTables
    state_path: tuple
    control_rows: int
    coefficient_rows: int


def scope_constraints(diagnostics):
    traces = {name: tuple(aru_cycles(diagnostics[name])) for name in SCOPE_F}
    constraints = []
    for i, control in enumerate(SCOPE_CONTROL):
        bases = {traces[name][i].control_base for name in traces}
        if len(bases) != 1:
            raise ValueError("Scope programs have different control inputs")
        base = bases.pop()
        # The plot shows each signal after the edge. For DP that is the next
        # pre-edge input, since U63 and the PROM output latches run on this edge.
        dp_levels = {(trace[i + 1].control_base >> 3) & 1 for trace in traces.values()}
        if dp_levels != {SCOPE_DP[i]}:
            raise ValueError("Diagnostic WCS DP/ does not align with the scope trace")
        # The SC/ observed on the next MC comes from the current D0.
        mask = CONTROL_PIN_MASK
        if i + 1 < len(SCOPE_SC):
            mask |= CONTROL_SC_MASK
            control |= SCOPE_SC[i + 1]
        constraints.append((base, mask, control, tuple(
            (traces[name][i].coefficient_base, SCOPE_F[name][i]) for name in traces
        )))
    return constraints


def scope_path(tables, cycles, initial_state=0, initial_sc=0):
    clock = AruPromClock(tables.control, tables.coefficient,
                         state=initial_state, sc_latch_n=initial_sc)
    addresses, outputs = [], []
    for cycle in cycles:
        addresses.append((cycle.control_base | clock.state,
                          cycle.coefficient_base | clock.state))
        outputs.append(clock.clock_addresses(cycle.control_base, cycle.coefficient_base))
    return addresses, outputs, (clock.state, clock.sc_latch_n)


def matches_scope(tables, diagnostics):
    for name in SCOPE_F:
        _, pins, end = scope_path(tables, aru_cycles(diagnostics[name]))
        if end != (0, SCOPE_SC[0]):
            return False
        for i, (pin, expected_f) in enumerate(zip(pins, SCOPE_F[name])):
            bits = pin.bcon3 << 1 | pin.bcon0_n << 2 | pin.areg_n << 3
            if (bits, pin.sc_n, pin.f & SCOPE_F_MASK) != (
                SCOPE_CONTROL[i], SCOPE_SC[i], expected_f,
            ):
                return False
    return True


def fit_scope(diagnostics):
    """Find one periodic fit to the measured pins, with a canonical ST renaming.

    Unknown rows/bits are filled with zero solely for this witness. The fit
    has no evidence about the numerical ARU result.
    """
    constraints = scope_constraints(diagnostics)

    def search(index, state, used, limit, control_rows, coefficient_rows, path):
        if index == len(constraints):
            control, coefficient = bytearray(512), bytearray(512)
            for address, value in control_rows.items():
                control[address] = value
            for address, value in coefficient_rows.items():
                coefficient[address] = value
            tables = PromTables(bytes(control), bytes(coefficient))
            if matches_scope(tables, diagnostics):
                return ScopeFit(tables, path, len(control_rows), len(coefficient_rows))
            return None

        base, mask, required, coefficients = constraints[index]
        next_coefficients = coefficient_rows.copy()
        for coefficient_base, value in coefficients:
            address = coefficient_base | state
            if address in next_coefficients and next_coefficients[address] != value:
                return None
            next_coefficients[address] = value
        address = base | state
        if address in control_rows:
            row = control_rows[address]
            if row & mask != required:
                return None
            return search(index + 1, row >> CONTROL_STATE_SHIFT, used, limit,
                          control_rows, next_coefficients, path + (state,))

        for next_state in range(min(used + 1, limit)):
            row = required | next_state << CONTROL_STATE_SHIFT
            result = search(index + 1, next_state, max(used, next_state + 1), limit,
                            {**control_rows, address: row}, next_coefficients, path + (state,))
            if result is not None:
                return result
        return None

    for limit in range(1, 9):
        fit = search(0, 0, 1, limit, {}, {}, ())
        if fit is not None:
            return fit
    raise ValueError("No periodic fit for the stated scope alignment")


def address_bases(traces):
    return (
        {cycle.control_base for trace in traces for cycle in trace},
        {cycle.coefficient_base for trace in traces for cycle in trace},
    )


def address_range(base):
    return range(base, base + 8)


def changed_group(data, base, bit):
    modified = bytearray(data)
    for address in address_range(base):
        modified[address] ^= bit
    return bytes(modified)


def build_witnesses(fit, preset_traces, diagnostic_traces):
    """Hold ST fixed and change ARU pins solely on unobserved, used rows."""
    examples = (0x1e8, 0x118)
    preset = address_bases(preset_traces)
    diagnostic = address_bases(diagnostic_traces)
    if any(base not in used - checked
           for base, used, checked in zip(examples, preset, diagnostic)):
        raise ValueError("Expected groups absent from the diagnostics were not found")
    tables = fit.tables
    return tables, PromTables(
        changed_group(tables.control, examples[0], 0x08),  # AREG/
        changed_group(tables.coefficient, examples[1], 0x04),  # F2
    )


def reachable_addresses(tables, cycles):
    """Exact address sets for this table from all initial ST labels."""
    reached = [set(), set()]
    # SC never enters a PROM address. Track the ST feedback at frame boundaries.
    visited = set()
    for initial in range(8):
        state = initial
        while state not in visited:
            visited.add(state)
            for cycle in cycles:
                address = cycle.control_base | state
                reached[0].add(address)
                reached[1].add(cycle.coefficient_base | state)
                state = (tables.control[address] >> CONTROL_STATE_SHIFT) & 7
    return reached


def write_address_trace(path, traces, example_tables):
    with path.open("w", newline="") as output:
        writer = csv.writer(output)
        writer.writerow(("HSP", "control_WCS_slot", "pre_edge_phase", "coefficient_WCS_slot",
                         "possible_control_rows", "possible_coefficient_rows", "read_register",
                         "example_ST", "example_control_row", "example_coefficient_row"))
        for slave, trace in enumerate(traces):
            addresses, _, _ = scope_path(example_tables, trace)
            for cycle, (control, coefficient) in zip(trace, addresses):
                writer.writerow((slave, cycle.slot, cycle.phase, cycle.coefficient_slot,
                                 f"{cycle.control_base:03x}–{cycle.control_base + 7:03x}",
                                 f"{cycle.coefficient_base:03x}–{cycle.coefficient_base + 7:03x}",
                                 cycle.read_register, control & 7, f"{control:03x}",
                                 f"{coefficient:03x}"))


def summarize(tracedir):
    diagnostics = diagnostic_programs(ROOT / "roms" / "480L-v410.zip")
    diagnostic_traces = [tuple(aru_cycles(program)) for program in diagnostics.values()]
    preset = [decode_wcs((tracedir / f"hsp{slave}.wcs").read_bytes()) for slave in range(2)]
    preset_traces = [tuple(aru_cycles(program)) for program in preset]
    fit = fit_scope(diagnostics)
    first, second = build_witnesses(fit, preset_traces, diagnostic_traces)

    write_address_trace(tracedir / "prom-addresses.csv", preset_traces, first)
    used = address_bases(preset_traces)
    checked = address_bases(diagnostic_traces)
    print("Physical address bases, ST0–2 expanded separately for each base:")
    for label, uses, checks in zip(("350-04721", "350-04722"), used, checked):
        print(f"  {label} ({len(uses) * 8} possible addresses):",
              " ".join(f"{base:03x}" for base in sorted(uses)))
        print("    Absent from all seven cartridge streams:",
              " ".join(f"{base:03x}" for base in sorted(uses - checks)))
    print(f"Scope fit: {fit.control_rows} control rows, {fit.coefficient_rows} coefficient rows")
    print("  Canonical ST path:", " ".join(map(str, fit.state_path)))
    print("  Completed tables are pin-level witnesses. No numerical ARU is assumed.")
    for trace in diagnostic_traces:
        if scope_path(first, trace) != scope_path(second, trace):
            raise AssertionError("Witnesses disagree on a diagnostic cycle")
    for slave, trace in enumerate(preset_traces):
        addresses_a, pins_a, _ = scope_path(first, trace)
        addresses_b, pins_b, _ = scope_path(second, trace)
        if addresses_a != addresses_b:
            raise AssertionError("Pin-only variants changed the ST path")
        for i in range(len(trace)):
            if pins_a[i].areg_n != pins_b[i].areg_n:
                print(f"  HSP{slave}: AREG/ differs at WCS {trace[i].slot} {trace[i].phase}, "
                      f"control row {addresses_a[i][0]:03x}")
                break
        for i in range(len(trace)):
            if pins_a[i].f != pins_b[i].f:
                print(f"  HSP{slave}: F2 differs at WCS {trace[i].slot} {trace[i].phase}, "
                      f"coefficient row {addresses_a[i][1]:03x}")
                break
        control, coefficient = reachable_addresses(first, trace)
        print(f"  Witness HSP{slave} control:", " ".join(f"{i:03x}" for i in sorted(control)))
        print(f"  Witness HSP{slave} coefficient:",
              " ".join(f"{i:03x}" for i in sorted(coefficient)))


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("trace_directory", type=Path)
    args = parser.parse_args(argv)
    summarize(args.trace_directory)


if __name__ == "__main__":
    main()
