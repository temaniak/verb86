"""Replaceable, sparse PROM candidates for the experimental HSP profile."""

import csv
from dataclasses import dataclass, replace

from .hsp import CONTROL_STATE_SHIFT, aru_cycles
from .prom_analysis import SCOPE_F, SCOPE_F_MASK, PromTables, matches_scope, scope_path

PROM_SIZE = 512
CONTROL = "350-04721"
COEFFICIENT = "350-04722"
# Both groups are outside the seven steady diagnostic WCS traces.
VARIANTS = {
    "baseline": None,
    "areg-register": (CONTROL, 0x1e8, 0x08),
    "coefficient-f2": (COEFFICIENT, 0x118, 0x04),
}


class UnresolvedProm(RuntimeError):
    pass


@dataclass(frozen=True)
class PromRow:
    value: int
    hypothesis: int = 0
    inferred: int = 0
    diagnostic: int = 0
    supplied: int = 0

    @property
    def defined(self):
        return self.hypothesis | self.inferred | self.diagnostic | self.supplied

    def with_diagnostic(self, mask):
        return replace(self, hypothesis=self.hypothesis & ~mask, inferred=self.inferred & ~mask,
                       diagnostic=self.diagnostic | mask)


class PromTable:
    def __init__(self, part, connected, rows):
        self.part = part
        self.connected = connected
        self.rows = dict(rows)

    def __len__(self):
        return PROM_SIZE

    def __getitem__(self, address):
        row = self.rows.get(address)
        missing = self.connected if row is None else self.connected & ~row.defined
        if missing:
            raise UnresolvedProm(f"{self.part} row {address:03x}, undefined output mask {missing:02x}")
        return row.value

    @classmethod
    def from_dump(cls, part, connected, data):
        if len(data) != PROM_SIZE:
            raise ValueError(f"{part} dump requires {PROM_SIZE} address-ordered bytes")
        return cls(part, connected, {
            address: PromRow(value, supplied=connected) for address, value in enumerate(data)
        })


def control_row(address, *, allow_short=False):
    """One hypothesized steady MC sequencer in the schematic's address space."""
    state = address & 7
    dp_n = bool(address & 0x08)
    dp_delayed_n = bool(address & 0x10)
    use_accumulator = bool(address & 0x20)
    short = not address & 0x40
    finishing = dp_n and not dp_delayed_n
    single = dp_n and dp_delayed_n
    if not address & 0x100 or (not dp_n and not dp_delayed_n):
        return None
    if short and not (allow_short and dp_n):
        return None

    bcon = 0
    sc_n = 1
    if not address & 0x80:
        # B/ still samples the fourth digit of the preceding word.
        if state not in ((0, 4) if dp_delayed_n else (4,)):
            return None
        next_state = 5 if single else 1
        areg_n = finishing
    elif single:
        if state not in (5, 6, 7):
            return None
        next_state = 0 if state == 7 else state + 1
        bcon = 0x06 if state == 5 else 0
        areg_n = not use_accumulator if state == 7 else True
        sc_n = state != 7
    else:
        if state not in (1, 2, 3):
            return None
        next_state = state + 1
        bcon = 0x06 if state == 1 and not finishing else 0
        areg_n = not use_accumulator if state == 1 else not (finishing and state == 3)
        sc_n = not (finishing and state == 3)
    if short and address & 0x80 and state == (5 if single else 1):
        sc_n = 0  # Candidate skip in the shift sequence, visible at the next MC.
    value = next_state << 4 | int(areg_n) << 3 | bcon | int(sc_n)
    if short:
        return PromRow(value, hypothesis=0x7f)
    return PromRow(value, hypothesis=0x78, inferred=0x07)


def coefficient_row(address, *, allow_single_multiply=False):
    """Encode supported hypotheses for F and CI0/ at the candidate's MC stages."""
    state = address & 7
    pins = (address >> 3) & 0x1f
    first_group = bool(address & 0x100)
    if state in (0, 5, 6, 7):
        # C=1f is the unity single-precision operation seen in Zero Delay.
        if not first_group:
            return None
        if pins == 0x1f:
            return PromRow({0: 0, 5: 5, 6: 4, 7: 4}[state], hypothesis=0x0f)
        if not allow_single_multiply:
            return None
        # Z80 at 0x0487 packs magnitude and sign, then complements the byte.
        code = pins ^ 0x1f
        index = (5, 6, 7, 0).index(state)
        value = ((code >> index) & 1) << 2
        if index == 3:
            value |= (code >> 3) & 2
        return PromRow(value, hypothesis=0x0f)

    digit = state - 1
    if first_group:
        f2 = ((pins ^ 0x1f) >> digit) & 1
        f0 = (pins >> 4) & 1 if digit == 0 else 0
        inferred = 0 if (address & ~7) == 0x118 else 0x04
        return PromRow(f2 << 2 | f0, hypothesis=0x0f ^ inferred, inferred=inferred)
    if digit == 3:
        return PromRow(0x04, hypothesis=0x0f)
    f2 = (pins >> digit) & 1
    enacc = digit == 0 and not pins & 0x08
    negative = digit == 1 and not pins & 0x10
    return PromRow(int(negative) << 3 | f2 << 2 | int(enacc) << 1,
                   hypothesis=0x0b, inferred=0x04)


def candidate_seed(program):
    """Set the candidate MC latches at a frame boundary in a steady WCS ring."""
    last = program[-1]
    single = last.dp_n and program[-2].dp_n and last.clock_enabled
    return {"state": 0 if single else 4, "sc_latch_n": int(not last.dp_n)}


def extend_program_rows(tables, programs):
    """Add candidate rows only where the supplied steady programs address them."""
    for program in programs:
        state = candidate_seed(program)["state"]
        for cycle in aru_cycles(program):
            address = cycle.control_base | state
            row = tables.control.rows.get(address)
            if row is None:
                row = control_row(address, allow_short=True)
                if row is None:
                    break  # The regular decoder reports the unresolved cycle.
                tables.control.rows[address] = row
            coefficient = cycle.coefficient_base | state
            if coefficient not in tables.coefficient.rows:
                candidate = coefficient_row(coefficient, allow_single_multiply=True)
                if candidate is not None:
                    tables.coefficient.rows[coefficient] = candidate
            state = (row.value >> CONTROL_STATE_SHIFT) & 7


def extend_wide_multiply(tables):
    # DP/ stays low while another coefficient byte is clocked. The model
    # uses the otherwise unused ST=5,6,7,0 sequence with DPDX/=0 to
    # clock four middle digits, preserving the first and last sequences.
    # These are pin hypotheses, including the encoding of the ST states.
    control = {0x144: 0x51, 0x1c5: 0x69, 0x1c6: 0x79, 0x1c7: 0x09}
    # B consumes the middle word's last digit before the upper group, even
    # if ACC/ or SHORT/ changes for the upper group's subsequent clocks.
    control.update(dict.fromkeys((0x108, 0x128, 0x148, 0x168), 0x19))
    for address, value in control.items():
        tables.control.rows.setdefault(address, PromRow(value, hypothesis=0x7f))
    for pins in range(16):
        # Z80 0x0650 leaves C4/ low in the middle byte and writes the
        # four active-low middle bits to C0/ through C3/.
        for bit, state in enumerate((5, 6, 7, 0)):
            value = ((pins ^ 15) >> bit & 1) << 2
            tables.coefficient.rows.setdefault(pins << 3 | state, PromRow(value, hypothesis=0x0f))


def build_proms(diagnostics, variant="baseline", *, control_dump=None, coefficient_dump=None,
                extension_programs=(), wide_multiply=False):
    control = {address: row for address in range(PROM_SIZE)
               if (row := control_row(address)) is not None}
    coefficient = {address: row for address in range(PROM_SIZE)
                   if (row := coefficient_row(address)) is not None}
    tables = PromTables(PromTable(CONTROL, 0x7f, control), PromTable(COEFFICIENT, 0x0f, coefficient))

    change = VARIANTS[variant]
    if change:
        part, base, mask = change
        table = tables.control if part == CONTROL else tables.coefficient
        for address in range(base, base + 8):
            if address in table.rows:
                row = table.rows[address]
                table.rows[address] = replace(row, value=row.value ^ mask)

    if not matches_scope(tables, diagnostics):
        raise ValueError("Candidate PROM sequencer disagrees with the service waveforms")
    for name in SCOPE_F:
        addresses, _, _ = scope_path(tables, aru_cycles(diagnostics[name]))
        for i, (control, coefficient) in enumerate(addresses[:len(SCOPE_F[name])]):
            # D0 is visible as SC/ on the next MC, including the last MC of the preceding frame.
            previous_control = addresses[i - 1][0]
            tables.control.rows[previous_control] = tables.control.rows[previous_control].with_diagnostic(1)
            tables.control.rows[control] = tables.control.rows[control].with_diagnostic(0x0e)
            row = tables.coefficient.rows[coefficient]
            tables.coefficient.rows[coefficient] = row.with_diagnostic(SCOPE_F_MASK)

    if wide_multiply:
        extend_wide_multiply(tables)
    extend_program_rows(tables, extension_programs)
    return PromTables(
        tables.control if control_dump is None else PromTable.from_dump(CONTROL, 0x7f, control_dump),
        tables.coefficient if coefficient_dump is None else
        PromTable.from_dump(COEFFICIENT, 0x0f, coefficient_dump),
    )


def write_provenance(path, tables, used):
    with path.open("w", newline="") as output:
        writer = csv.writer(output)
        writer.writerow(("part", "address", "value", "schematic_nc_mask", "diagnostic_mask",
                         "inferred_mask", "hypothesis_mask", "supplied_mask", "undefined_mask",
                         "used_by_render"))
        for table, addresses in zip((tables.control, tables.coefficient), used):
            for address in range(PROM_SIZE):
                row = table.rows.get(address, PromRow(0))
                mask_columns = (0xff ^ table.connected, row.diagnostic, row.inferred, row.hypothesis,
                                row.supplied, table.connected & ~row.defined)
                writer.writerow((table.part, f"{address:03x}", f"{row.value:02x}" if row.defined else "",
                                 *(f"{mask:02x}" for mask in mask_columns), int(address in addresses)))
