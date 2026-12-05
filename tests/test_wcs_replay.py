from dataclasses import replace
from hashlib import sha256
import json
import os
from pathlib import Path
import tempfile
import unittest
import wave

from src.hsp import WCS_BYTES, aru_cycles, bus_slots, decode_wcs
from src.wcs_replay import read_timeline


RUNTIME_DIRECTORY = os.environ.get("LEXICON_RUNTIME_DIRECTORY")


class FetchBoundaryTests(unittest.TestCase):
    def test_write_lands_on_first_fetch_of_its_slot(self):
        blank = bytes(WCS_BYTES)
        final = bytearray(blank)
        final[2 * 80 + 3] = 0x5a
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "bus.csv"
            path.write_text("zclk,slave,kind,pc,address,bytes\n"
                            "3,0,wcs,0607,4283,a5\n"
                            "4,0,wcs,0607,4283,5a\n")
            trace = read_timeline(path, (blank, blank), (final, blank), 2)
            late = read_timeline(path, (blank, blank), (final, blank), 2, write_delay=1)
        self.assertEqual(trace.transitions[0][0][3].coefficient_n, 0xa5)
        self.assertEqual(trace.transitions[1][0][3].coefficient_n, 0x5a)
        self.assertEqual(list(late.transitions), [1])
        self.assertEqual(late.transitions[1][0][3].coefficient_n, 0x5a)

    def test_aru_and_mmu_frame_overlap(self):
        current = list(decode_wcs(bytes(WCS_BYTES)))
        current[0] = replace(current[0], multiply=4)
        previous = current[:]
        previous[-1] = replace(previous[-1], coefficient_n=0xe0)
        cycles = list(aru_cycles(current, previous=previous))
        self.assertEqual(cycles[1].coefficient_base & 0xf8, 7 << 3)
        self.assertEqual(list(aru_cycles(current))[1].coefficient_base & 0xf8, 0)
        following_word = replace(current[0], offset=0x5aaa)
        self.assertEqual(bus_slots(current, next_word=following_word)[-1].relative_delay, 0xa555)


@unittest.skipUnless(RUNTIME_DIRECTORY, "Set LEXICON_RUNTIME_DIRECTORY to a native runtime capture")
class LiveWcsTests(unittest.TestCase):
    def setUp(self):
        self.root = Path(RUNTIME_DIRECTORY)
        self.output = self.root / "experimental-runtime-hall"
        self.report = json.loads((self.output / "report.json").read_text())

    def test_original_irq_handshake_and_wcs_writes(self):
        log = (self.root / "loader-bus.csv").read_text()
        self.assertIn(",im1_injected,0038,1d00,04\n", log)
        self.assertIn(",write,0066,1d00,00\n", log)
        self.assertIn(",write,076d,4002,00\n", log)
        self.assertIn(",write,0324,4003,", log)
        self.assertIn(",write,0255,4000,01\n", log)
        self.assertIn(",write,02c0,4000,00\n", log)
        for name, result in self.report["renders"].items():
            capture = self.root / f"{name}-runtime.csv"
            self.assertEqual(sha256(capture.read_bytes()).hexdigest(), result["native_trace_sha256"])
            events = result["native_events"]
            self.assertGreater(events["timer_irqs"], 100)
            if name == "silence":
                self.assertEqual(events["transition_count"], 0)
            else:
                for values in events["peak_values"]:
                    self.assertEqual(values["40200000"], 1)
                self.assertGreater(events["peak_values"][0]["00000000"], 100)
                self.assertEqual(events["peak_values"][1].get("00000000", 0), 0)
                self.assertGreater(events["transition_count"], 100)
                self.assertIn(",wcs,0607,", capture.read_text())

    def test_impulse_predelay_decay_and_silence(self):
        self.assertTrue(self.report["experimental"])
        self.assertEqual(self.report["sample_rate"], 48_000)
        self.assertEqual(self.report["dynamic_predelay_shift_frames"], {"L": 1152, "R": 1152})
        self.assertEqual(set(self.report["renders"]), {
            "silence", "stereo-impulse", "predelay-edited-stereo-impulse",
        })
        for name, result in self.report["renders"].items():
            for kind in ("static", "dynamic"):
                path = self.output / f"{kind}-{name}.wav"
                with wave.open(str(path), "rb") as wav:
                    self.assertEqual(wav.getparams()[:4], (2, 3, 48_000, result["frames"]))
                    pcm = wav.readframes(wav.getnframes())
                self.assertEqual(sha256(pcm).hexdigest(), result[kind]["pcm_sha256"])
                if name == "silence":
                    self.assertFalse(any(pcm))
                    continue
                for channel in result[kind]["channels"].values():
                    self.assertGreater(channel["peak"], 0)
                    self.assertEqual(channel["clipped"], 0)
                    energy, mean = channel["energy_per_100ms"], channel["mean_per_100ms"]
                    ac_energy = [total - 4800 * avg ** 2 for total, avg in zip(energy, mean)]
                    self.assertGreater(max(ac_energy[:10]), max(ac_energy[-5:]))
            if name != "silence":
                for change in result["difference"].values():
                    self.assertGreater(change["changed_frames"], 0)


if __name__ == "__main__":
    unittest.main()
