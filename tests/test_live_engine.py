import csv
from hashlib import sha256
import json
import os
from pathlib import Path
import tempfile
import unittest

from src.catalog import load_catalog
from src.experimental_render import pcm24, write_wave
from src.factory_smoke import board_gap
from src.live_engine import load_wave
from tools.verify_live_engine import compare_run


ROOT = Path(__file__).resolve().parents[1]
LIVE_DIRECTORY = os.environ.get("LEXICON_LIVE_DIRECTORY")
CATALOG_COVERAGE = os.environ.get("LEXICON_CATALOG_COVERAGE")
FACTORY_LIVE = os.environ.get("LEXICON_LIVE_FACTORY_DIRECTORY")


class CatalogTests(unittest.TestCase):
    def test_v410_factory_slots_and_descriptors(self):
        catalog = load_catalog()
        self.assertEqual(len(catalog["banks"]), 21)
        self.assertEqual(len(catalog["programs"]), 205)
        algorithms = {a["id"]: a for a in catalog["algorithms"]}
        self.assertEqual(sum(a["source"] == "host-rom" for a in algorithms.values()), 33)
        self.assertEqual({i for i, a in algorithms.items() if not a["programs"]}, {1, 17, 44, 134, 140})
        self.assertEqual({i for i, a in algorithms.items() if a["source"] == "classic-cart"}, {131, 133, 135, 138})
        programs = {p["slot"]: p for p in catalog["programs"]}
        self.assertEqual(programs["1.1"]["algorithm"], 2)
        self.assertEqual(programs["6.2"]["algorithm"], 3)
        self.assertEqual({p["slot"] for p in programs.values() if p["sme"]}, {"7.9", "7.0"})
        self.assertEqual(catalog["banks"][3]["slots"][5:], [None] * 5)

    def test_input_wave_preserves_signed_codes(self):
        codes = ((0x1ffff, -0x20000), (-7, 42))
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "input.wav"
            write_wave(path, pcm24(codes))
            self.assertEqual(load_wave(path), codes)

    @unittest.skipUnless(CATALOG_COVERAGE, "Set LEXICON_CATALOG_COVERAGE to a factory report")
    def test_each_factory_slot_and_algorithm_has_an_outcome(self):
        result = json.loads(Path(CATALOG_COVERAGE).read_text())
        reference = load_catalog()
        self.assertEqual({p["slot"] for p in result["programs"]}, {p["slot"] for p in reference["programs"]})
        self.assertEqual({a["id"] for a in result["algorithms"]}, {a["id"] for a in reference["algorithms"]})
        self.assertFalse(any(p["native"] == "unattempted" for p in result["programs"]))
        self.assertTrue(any(p["native"] == "active-wcs" and p["pcm"] == "blocked" for p in result["programs"]))


@unittest.skipUnless(LIVE_DIRECTORY, "Set LEXICON_LIVE_DIRECTORY to the live engine checks")
class LiveEngineTests(unittest.TestCase):
    def report(self, case):
        return json.loads((Path(LIVE_DIRECTORY) / case / "report.json").read_text())

    @staticmethod
    def events(report):
        with (Path(report["firmware_capture"]) / "live-bus.csv").open() as source:
            return list(csv.DictReader(source))

    def test_real_input_peak_path_and_repeatability(self):
        silence, stereo, repeat = (self.report(name) for name in ("silence", "stereo", "stereo-repeat"))
        self.assertEqual(silence["active_wcs_writes"], [0, 0])
        self.assertTrue(all(values["peak"] == 0 for values in silence["channels"].values()))
        self.assertEqual(stereo["pcm_sha256"], repeat["pcm_sha256"])
        self.assertNotEqual(stereo["block_size"], repeat["block_size"])
        self.assertGreater(stereo["active_wcs_writes"][0], 1000)
        late = self.report("late-stock")
        peaks = [row for row in self.events(late) if row["kind"] == "peak_dma" and row["bytes"] != "00000000"]
        self.assertEqual({row["bytes"] for row in peaks}, {"4c300000"})
        self.assertTrue(all(int(row["zclk"]) > 16000 * 80 for row in peaks))

    def test_native_midstream_edit_and_previous_delay(self):
        stock, edited = (self.report(name) for name in ("late-stock", "late-edit"))
        for channel in ("L", "R"):
            self.assertEqual(edited["channels"][channel]["first_nonzero"] -
                             stock["channels"][channel]["first_nonzero"], 1152)
        events = self.events(edited)
        start, done = (next(row for row in events if row["kind"] == kind) for kind in ("parameter_start", "parameter_done"))
        self.assertEqual(int(start["zclk"]), 2048 * 80)
        self.assertEqual(start["bytes"], "0018")
        self.assertLess(int(done["zclk"]), 16000 * 80)
        self.assertEqual({row["slave"] for row in events if row["kind"] == "reti"}, {"0", "1"})
        self.assertTrue(any(row["kind"] == "wcs" and int(start["zclk"]) < int(row["zclk"]) < int(done["zclk"])
                            for row in events))
        reference = json.loads((ROOT / "tests" / "fixtures" / "double_delay_6_2.json").read_text())
        with (Path(LIVE_DIRECTORY) / "delay" / "output.wav").open("rb") as wav:
            self.assertEqual(sha256(wav.read()).hexdigest(), reference["wav_sha256"]["experimental-stereo-impulse.wav"])


@unittest.skipUnless(FACTORY_LIVE, "Set LEXICON_LIVE_FACTORY_DIRECTORY to the factory verification runs")
class LiveFactoryTests(unittest.TestCase):
    def setUp(self):
        self.root = Path(FACTORY_LIVE)

    def matrix(self, name):
        report = json.loads((self.root / name / "report.json").read_text())
        self.assertEqual(report["sample_rate"], 48_000)
        return {p["slot"]: p for p in report["programs"]}

    def test_a_factory_program_was_attempted_for_every_one_board_descriptor(self):
        catalog = load_catalog()
        algorithms = {a["id"]: a for a in catalog["algorithms"]}
        eligible = {p["algorithm"] for p in catalog["programs"] if not board_gap(p, algorithms[p["algorithm"]])}
        cases = self.matrix("matrix")
        self.assertEqual({p["algorithm"] for p in cases.values()}, eligible)
        self.assertEqual(len(cases), len(eligible))
        self.assertTrue(all(p["preparation"] != "unattempted" for p in cases.values()))

    def test_factory_parameters_change_live_pcm(self):
        cases = (("matrix-restart", ("1.1", "6.2", "11.1")), ("matrix-parameter", ("2.1", "13.1")),
                 ("matrix-final", ("15.1",)))
        for folder, slots in cases:
            rows = self.matrix(folder)
            for slot in slots:
                with self.subTest(slot=slot):
                    row = rows[slot]
                    self.assertEqual(row["stock"], "rendered")
                    self.assertTrue(row["silent"])
                    self.assertTrue(all(row["input_sensitive"].values()))
                    self.assertNotEqual(row["pcm_sha256"]["left"], row["pcm_sha256"]["right"])
                    self.assertEqual(row["parameter"], "pcm-changed")
                    self.assertTrue(row["edited_repeatable"])
                    for stimulus in ("left", "right"):
                        self.assertTrue(all(v["clipped"] == 0 for v in row["channels"][stimulus].values()))
                    self.assertTrue(all(v["clipped"] == 0 for v in row["edited_channels"].values()))
                    base = self.root / folder / slot
                    compare_run(base / "left-repeat", base / "left")
                    compare_run(base / "edited-repeat", base / "edited")

    def test_hall_and_double_delay_have_the_expected_onset_shift(self):
        rows = self.matrix("matrix-restart")
        for slot, expected in (("1.1", (1152, 1152)), ("6.2", (128, 0))):
            with self.subTest(slot=slot):
                row = rows[slot]
                metric = "first_nonzero_relative_to_impulse"
                offsets = tuple(row["edited_channels"][c][metric] - row["channels"]["left"][c][metric] for c in "LR")
                self.assertEqual(offsets, expected)

    def test_rhall_and_ambience_original_cpu_paths_match_at_full_tail_length(self):
        for preset in ("rhall", "ambience"):
            with self.subTest(preset=preset):
                actual = self.root / f"{preset}-live-audition"
                compare_run(actual, self.root / f"{preset}-jvm-audition")
                report = json.loads((actual / "report.json").read_text())
                self.assertEqual(report["frames"], 420_000)
                self.assertTrue(all(report["active_wcs_writes"]))
                for channel in report["channels"].values():
                    self.assertGreater(channel["peak"], 0)
                    self.assertEqual(channel["clipped"], 0)
                    energy, mean = channel["energy_per_100ms"], channel["mean_per_100ms"]
                    ac_energy = [total - 4800 * avg ** 2 for total, avg in zip(energy[:-1], mean[:-1])]
                    self.assertGreater(max(ac_energy), ac_energy[-1])


if __name__ == "__main__":
    unittest.main()
