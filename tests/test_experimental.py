import csv
from dataclasses import replace
from hashlib import sha256
import json
import os
from pathlib import Path
import unittest
import wave

from src.experimental_aru import AruProgram, AruUnit, UnresolvedArithmetic, compile_aru, decode_instruction
from src.experimental_prom import VARIANTS, build_proms, candidate_seed
from src.experimental_render import check_diagnostic_vectors, compile_board, render_pcm
from src.hsp import AruPins, DabPath, MicroWord, WetBus, bus_slots, decode_wcs
from src.prom_analysis import diagnostic_programs, matches_scope

ARCHIVE = Path(__file__).resolve().parents[1] / "roms" / "480L-v410.zip"
PRESET_DIRECTORY = os.environ.get("LEXICON_PRESET_DIRECTORY")
EXPERIMENT_DIRECTORY = os.environ.get("LEXICON_EXPERIMENT_DIRECTORY")
REFERENCE = json.loads((Path(__file__).parent / "fixtures" / "double_delay_6_2.json").read_text())


class CoefficientTests(unittest.TestCase):
    def test_sign_only_digit_is_zero_with_the_original_accumulate_flag(self):
        # Pins at HSP0 slot 79 in Large RHall while lowering Bass Multiply.
        previous = MicroWord(0xffff, 0x00, 0xcd, 0xe0, 0xbb)
        word = MicroWord(0xfefc, 0xef, 0xcb, 0xe0, 0x3f)
        c, d, a, b = (AruPins(1, 1, 1, 1, 0, 0), AruPins(0, 0, 1, 1, 0, 0),
                      AruPins(0, 0, 0, 1, 0, 0), AruPins(0, 0, 0, 0, 2, 0))
        for accumulate in (False, True):
            pins = (c, d, replace(a, areg_n=not accumulate), b)
            instruction = decode_instruction(word, previous, pins, 3)
            self.assertEqual(instruction.digit, 0)
            self.assertTrue(instruction.negate)
            self.assertEqual(instruction.accumulate, accumulate)
            aru = AruUnit(AruProgram((word,), (instruction,), ()))
            for operand in (-131072, 131071):
                aru.multiply(operand, instruction.digit, 1234, instruction)
                self.assertEqual(aru.accumulator, 1234 if accumulate else 0)


@unittest.skipUnless(ARCHIVE.is_file(), "Local diagnostic cartridge archive is required")
class ExperimentalTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.diagnostics = diagnostic_programs(ARCHIVE)
        cls.tables = build_proms(cls.diagnostics)

    def test_waveforms_and_numeric_diagnostics_for_each_variant(self):
        for variant in VARIANTS:
            with self.subTest(variant=variant):
                tables = build_proms(self.diagnostics, variant)
                self.assertTrue(matches_scope(tables, self.diagnostics))
                vectors = check_diagnostic_vectors(self.diagnostics, tables)
                self.assertEqual(sum(map(len, vectors.values())), 8)
                for cases in vectors.values():
                    for vector in cases:
                        self.assertEqual(vector["actual"], vector["expected"])

    def test_two_in_four_out_runs_with_no_transfer_injection(self):
        page = self.diagnostics["Two In Four Out"]
        wet = WetBus()
        wet.inputs = (0x12345, 0x23456)
        dab = DabPath(0, wet)
        aru = AruUnit(compile_aru(page, self.tables))
        slots = bus_slots(page)
        for _ in range(2):
            for pc, op in enumerate(slots):
                aru.cycle(pc, op, dab)
            dab.dam.end_sample()
        left, right = wet.inputs
        self.assertEqual(wet.outputs, [right, right, left, left])

    def test_full_delay_reads_back_through_original_wcs_after_wrap(self):
        page = self.diagnostics["MMU and Full Delay"]
        wet = WetBus()
        wet.xreg_in = 0xaaaa40 >> 6
        dab = DabPath(0, wet)
        aru = AruUnit(compile_aru(page, self.tables))
        slots = bus_slots(page)
        for frame in range(65_536):
            if frame == 1:
                wet.xreg_in = 0x555580 >> 6
            for pc, op in enumerate(slots):
                aru.cycle(pc, op, dab)
            dab.dam.end_sample()
        self.assertEqual(wet.xreg_out, 0)
        self.assertEqual(dab.dam.position, 0)
        # Slot 79 first reads XREG in frame 0, after that frame's memory write.
        for expected in (0, 0xd55500, 0x2aaac0):
            for pc, op in enumerate(slots):
                aru.cycle(pc, op, dab)
            dab.dam.end_sample()
            self.assertEqual(wet.xreg_out << 6, expected)

    def test_undefined_bits_and_arithmetic_fail_closed(self):
        with self.assertRaisesRegex(UnresolvedArithmetic, "01/B.*350-04721 row 10c"):
            compile_aru(self.diagnostics["All Pass"], self.tables)
        tables = build_proms(self.diagnostics)
        coefficient = tables.coefficient.rows[0x1f8]
        self.assertEqual(coefficient.diagnostic, 5)
        tables.coefficient.rows[0x1f8] = replace(coefficient, hypothesis=0)
        with self.assertRaisesRegex(UnresolvedArithmetic, "00/B.*350-04722 row 1f8.*0a"):
            compile_aru(self.diagnostics["xAA"], tables)

    def test_short_profile_matches_original_all_pass_xreg_masks(self):
        page = self.diagnostics["All Pass"]
        tables = build_proms(self.diagnostics, extension_programs=(page,))
        compiled = compile_aru(page, tables, **candidate_seed(page))
        self.assertEqual(compiled.instructions[1].shift, 7)
        self.assertEqual(compiled.instructions[3].shift, 8)
        slots = bus_slots(page)
        for value, expected in ((0xa5a540, 0xa571), (0x5a5a80, 0x5a8e)):
            wet = WetBus()
            wet.xreg_in = value >> 6
            dab = DabPath(0, wet)
            aru = AruUnit(compiled)
            for _ in range(128):
                for pc, op in enumerate(slots):
                    aru.cycle(pc, op, dab)
                dab.dam.end_sample()
            # The diagnostic 68008 checks the top two bytes of XREG.
            self.assertEqual(wet.xreg_out >> 2, expected)

    def test_tables_can_be_replaced_without_changing_the_arithmetic(self):
        page = self.diagnostics["xAA"]
        compiled = compile_aru(page, self.tables)
        for chip in ("control", "coefficient"):
            with self.subTest(chip=chip):
                model = getattr(self.tables, chip)
                fixture = bytes(model.rows[i].value if i in model.rows else 0 for i in range(len(model)))
                tables = build_proms(self.diagnostics, **{f"{chip}_dump": fixture})
                self.assertEqual(getattr(tables, chip).rows[0].supplied, model.connected)
                self.assertEqual(compiled, compile_aru(page, tables))
        with self.assertRaisesRegex(ValueError, "512 address-ordered bytes"):
            build_proms(self.diagnostics, control_dump=bytes(511))

    @unittest.skipUnless(PRESET_DIRECTORY, "Set LEXICON_PRESET_DIRECTORY to a Ghidra run directory")
    def test_disputed_prom_outputs_change_microcode_pcm(self):
        path = Path(PRESET_DIRECTORY)
        pages = tuple(decode_wcs((path / f"hsp{i}.wcs").read_bytes()) for i in range(2))
        expected = {"baseline": (63507, 15565), "areg-register": (0, 0), "coefficient-f2": (61239, 14474)}
        for name, peaks in expected.items():
            with self.subTest(variant=name):
                source = build_proms(self.diagnostics, name)
                compiled = compile_board(pages, source)
                frames = render_pcm(compiled, (0x10000, 0), 2507)
                self.assertFalse(any(left or right for left, right in frames[:1253]))
                self.assertEqual((frames[1253][0], frames[2506][0]), peaks)
                if name == "areg-register":
                    self.assertFalse(any(left or right for left, right in frames))


@unittest.skipUnless(EXPERIMENT_DIRECTORY, "Set LEXICON_EXPERIMENT_DIRECTORY to a rendered run")
class WavTests(unittest.TestCase):
    def test_double_delay_reference_hashes_and_parameters(self):
        root = Path(EXPERIMENT_DIRECTORY)
        report = json.loads((root / "report.json").read_text())
        for key in ("variant", "sample_rate", "frames", "initial_prom_state",
                    "stock_wcs_sha256", "edited_wcs_sha256"):
            self.assertEqual(report[key], REFERENCE[key], key)
        trace = Path(report["trace_directory"])
        log = (trace / "preset.log").read_text()
        self.assertIn(f"Factory parameter words: {REFERENCE['factory_parameter_words']}", log)
        self.assertIn(REFERENCE["delay_edit"], log)

        with (root / "prom-provenance.csv").open(newline="") as manifest:
            rows = [row for row in csv.DictReader(manifest) if row["used_by_render"] == "1"]
        self.assertEqual(len(rows), REFERENCE["used_prom_rows"])
        values = "".join(f"{row['part']} {row['address']} {row['value']}\n" for row in rows)
        self.assertEqual(sha256(values.encode("ascii")).hexdigest(), REFERENCE["used_prom_sha256"])
        self.assertEqual({path.name for path in root.glob("*.wav")}, set(REFERENCE["wav_sha256"]))
        for filename, expected in REFERENCE["wav_sha256"].items():
            self.assertEqual(sha256((root / filename).read_bytes()).hexdigest(), expected, filename)

    def test_experimental_wavs_and_live_branch_timing(self):
        root = Path(EXPERIMENT_DIRECTORY)
        report = json.loads((root / "report.json").read_text())
        self.assertTrue(report["experimental"])
        self.assertEqual(report["variant"], "baseline")
        self.assertTrue(report["stock_stereo_repeat_equal"])

        samples = {}
        for case in report["renders"]:
            with wave.open(str(root / f"experimental-{case}.wav"), "rb") as wav:
                self.assertEqual(wav.getparams()[:4], (2, 3, 48_000, 32_000))
                pcm = wav.readframes(wav.getnframes())
            self.assertEqual(sha256(pcm).hexdigest(), report["renders"][case]["pcm_sha256"])
            self.assertEqual(len(pcm), 32_000 * 6)
            values = [int.from_bytes(pcm[i:i + 3], "little", signed=True) for i in range(0, len(pcm), 3)]
            self.assertTrue(all(value & 0x3f == 0 for value in values))
            self.assertFalse(any(value in (-0x800000, 0x7fffc0) for value in values))
            samples[case] = tuple(zip(values[::2], values[1::2]))

        self.assertFalse(any(left or right for left, right in samples["silence"]))
        self.assertTrue(any(left and right for left, right in samples["stereo-impulse"]))
        left = [pair[0] for pair in samples["left-impulse"]]
        edited_left = [pair[0] for pair in samples["delay-1-l-changed-left-impulse"]]
        right = [pair[1] for pair in samples["right-impulse"]]
        edited_right = [pair[1] for pair in samples["delay-1-l-changed-right-impulse"]]
        times = REFERENCE["primary_dac_frames"]
        short_l, repeat_l = times["short_left"]
        new_l, new_repeat_l = times["short_left_edited"]
        short_r, repeat_r, long_r = times["right"]
        long_l = times["long_left"]
        self.assertFalse(any(left[:short_l]))
        self.assertFalse(any(edited_left[:new_l]))
        self.assertFalse(any(right[:short_r]))
        self.assertGreater(left[short_l], left[repeat_l])
        self.assertGreater(left[repeat_l], 0)
        self.assertGreater(right[short_r], right[repeat_r])
        self.assertGreater(right[repeat_r], 0)
        self.assertEqual((left[short_l], left[repeat_l]), (edited_left[new_l], edited_left[new_repeat_l]))
        self.assertGreater(left[long_l], 0)
        self.assertEqual(left[long_l], edited_left[long_l])
        self.assertGreater(right[long_r], 0)
        self.assertEqual(right, edited_right)
        old_cross, new_cross = times["cross_right_from_left"]
        cross = samples["left-impulse"][old_cross][1]
        self.assertLess(cross, 0)
        self.assertEqual(cross, samples["delay-1-l-changed-left-impulse"][new_cross][1])


if __name__ == "__main__":
    unittest.main()
