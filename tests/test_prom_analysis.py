import os
from pathlib import Path
import unittest

from src.hsp import CONTROL_STATE_SHIFT, aru_cycles, decode_wcs
from src.prom_analysis import (
    DIAGNOSTIC_PAGES,
    PromTables,
    address_bases,
    address_range,
    build_witnesses,
    diagnostic_programs,
    fit_scope,
    matches_scope,
    reachable_addresses,
    scope_path,
)

ARCHIVE = Path(__file__).resolve().parents[1] / "roms" / "480L-v410.zip"
PRESET_DIRECTORY = os.environ.get("LEXICON_PRESET_DIRECTORY")


def relabel_states(tables, shift):
    """Apply a test permutation to both input ST and the control feedback."""
    control, coefficient = bytearray(512), bytearray(512)
    for address, row in enumerate(tables.control):
        renamed = (address & ~7) | ((address + shift) & 7)
        state = (row >> CONTROL_STATE_SHIFT) & 7
        control[renamed] = (row & 0x8f) | (((state + shift) & 7) << CONTROL_STATE_SHIFT)
        coefficient[renamed] = tables.coefficient[address]
    return PromTables(bytes(control), bytes(coefficient))


@unittest.skipUnless(ARCHIVE.is_file(), "Local diagnostic cartridge archive is required")
class PromAuditTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.diagnostics = diagnostic_programs(ARCHIVE)
        cls.diagnostic_traces = tuple(tuple(aru_cycles(page)) for page in cls.diagnostics.values())
        cls.fit = fit_scope(cls.diagnostics)

    def test_scope_pin_constraints(self):
        self.assertTrue(matches_scope(self.fit.tables, self.diagnostics))
        self.assertEqual((self.fit.control_rows, self.fit.coefficient_rows), (11, 17))

    @unittest.skipUnless(PRESET_DIRECTORY, "Set LEXICON_PRESET_DIRECTORY to a Ghidra run directory")
    def test_preset_address_envelope_and_disagreeing_pins(self):
        directory = Path(PRESET_DIRECTORY)
        log = (directory / "preset.log").read_text()
        for address in DIAGNOSTIC_PAGES.values():
            self.assertIn(f"Diagnostic cartridge {address:06x} -> 480 verified WCS bytes", log)
        programs = [decode_wcs((directory / f"hsp{i}.wcs").read_bytes()) for i in range(2)]
        preset_traces = [tuple(aru_cycles(program)) for program in programs]
        self.assertEqual([len(trace) for trace in preset_traces], [320, 320])
        control, coefficient = address_bases(preset_traces)
        tested_control, tested_coefficient = address_bases(self.diagnostic_traces)
        self.assertEqual(control, {0x148, 0x150, 0x158, 0x168, 0x178,
                                   0x1c8, 0x1d0, 0x1d8, 0x1e8, 0x1f8})
        self.assertEqual(coefficient, {0x028, 0x080, 0x0a8, 0x0b8, 0x0c0, 0x0d0, 0x0f8,
                                       0x100, 0x118, 0x190, 0x1d8, 0x1e8, 0x1f8})
        self.assertEqual(control - tested_control, {0x168, 0x1e8})
        self.assertEqual(coefficient - tested_coefficient,
                         {0x080, 0x0a8, 0x0b8, 0x0c0, 0x0f8, 0x118, 0x190, 0x1d8, 0x1e8})

        a, b = build_witnesses(self.fit, preset_traces, self.diagnostic_traces)
        self.assertTrue(matches_scope(b, self.diagnostics))
        for trace in self.diagnostic_traces:
            for state in range(8):
                for sc in (0, 1):
                    self.assertEqual(scope_path(a, trace, state, sc), scope_path(b, trace, state, sc))

        for slave, trace in enumerate(preset_traces):
            addresses, pins_a, _ = scope_path(a, trace)
            addresses_b, pins_b, _ = scope_path(b, trace)
            self.assertEqual(addresses, addresses_b)
            first_areg = next(i for i, (p, q) in enumerate(zip(pins_a, pins_b)) if p.areg_n != q.areg_n)
            first_f2 = next(i for i, (p, q) in enumerate(zip(pins_a, pins_b)) if p.f != q.f)
            self.assertEqual((trace[first_areg].slot, trace[first_areg].phase, addresses[first_areg][0]),
                             (49 + slave * 2, "C", 0x1e8))
            self.assertEqual((trace[first_f2].slot, trace[first_f2].phase, addresses[first_f2][1]),
                             (60 + slave * 2, "C", 0x118))
            renamed_rows = [set(), set()]
            for shift in range(8):
                renamed = relabel_states(a, shift)
                _, pins, _ = scope_path(renamed, trace, initial_state=shift)
                self.assertEqual(pins, pins_a)
                for union, rows in zip(renamed_rows, reachable_addresses(renamed, trace)):
                    union.update(rows)
            for union, bases in zip(renamed_rows, address_bases((trace,))):
                self.assertEqual(union, {row for base in bases for row in address_range(base)})


if __name__ == "__main__":
    unittest.main()
