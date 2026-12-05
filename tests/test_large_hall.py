from hashlib import sha256
import json
import os
from pathlib import Path
import unittest
import wave

from src.double_delay import wet_schedule
from src.large_hall import load_settled

HALL_DIRECTORY = os.environ.get("LEXICON_HALL_DIRECTORY")
STATIC_REFERENCE = json.loads((Path(__file__).parent / "fixtures" / "large_hall_1_1_static.json").read_text())


@unittest.skipUnless(HALL_DIRECTORY, "Set LEXICON_HALL_DIRECTORY to a Large Hall Ghidra run")
class LargeHallTraceTests(unittest.TestCase):
    def test_native_68008_and_two_z80_loaders(self):
        path = Path(HALL_DIRECTORY)
        log = (path / "preset.log").read_text()
        self.assertIn("68008 ADDX carry chain verified", log)
        self.assertIn("Factory 1.1 index=1, algorithm=2, status=4, slaves=2, mode=0", log)
        self.assertIn("Factory parameter words: " + STATIC_REFERENCE["factory_parameter_words"], log)
        self.assertIn("Live Pre-Delay: 000c -> 0018", log)
        self.assertEqual(log.count("same as pass 10=true"), 4)
        for i in range(2):
            self.assertIn(f"HSP{i} object DMA 08a82a -> 1b00, 512 bytes", log)
            self.assertIn(f"HSP{i} object DMA 08aa2e -> 0b00, 1024 bytes", log)
            self.assertIn(f"HSP{i} command 04\nHSP{i} PGSEL <- 1\nHSP{i} PGSEL <- 0", log)
            self.assertNotEqual((path / f"hsp{i}.wcs").read_bytes(),
                                (path / f"hsp{i}-settled.wcs").read_bytes())
        for name, digest in STATIC_REFERENCE["sha256"].items():
            if name.endswith(".wcs"):
                self.assertEqual(sha256((path / name).read_bytes()).hexdigest(), digest, name)

        original, _ = load_settled(path, "")
        changed, _ = load_settled(path, "-delay")
        self.assertEqual({event for event in wet_schedule(original) if event[-1] >= 0x18}, {
            (37, 0, "write", 0x18), (39, 1, "write", 0x19),
            (41, 0, "read", 0x1c), (43, 1, "read", 0x1d),
        })
        for i, words in enumerate(original):
            slot = 27 - 2 * i
            self.assertEqual(words[slot].offset - changed[i][slot].offset, 1152)

    def test_pcm_decay_routing_and_predelay(self):
        root = Path(HALL_DIRECTORY) / "experimental-large-hall"
        report_path = root / "report.json"
        self.assertTrue(report_path.is_file(), "Run python3 -m src.large_hall to generate PCM")
        for name, digest in STATIC_REFERENCE["sha256"].items():
            if not name.endswith(".wcs"):
                self.assertEqual(sha256((root / name).read_bytes()).hexdigest(), digest, name)
        report = json.loads(report_path.read_text())
        self.assertTrue(report["experimental"])
        self.assertEqual(report["preset"], "1.1 Large Hall")
        self.assertEqual(report["predelay_shift_frames"], [1152, 1152])
        self.assertEqual({key: value[:4] for key, value in report["all_pass_xreg"].items()}, {
            "a5a540": "a571", "5a5a80": "5a8e",
        })

        self.assertEqual(set(report["renders"]), {"silence", "left-impulse", "right-impulse",
                                                "predelay-edited-left-impulse"})
        samples = {}
        for name, metadata in report["renders"].items():
            expected_frames = 16_000 if name.startswith("predelay") else 96_000
            with wave.open(str(root / f"experimental-large-hall-{name}.wav"), "rb") as wav:
                self.assertEqual(wav.getparams()[:4], (2, 3, 48_000, expected_frames))
                payload = wav.readframes(wav.getnframes())
            self.assertEqual(sha256(payload).hexdigest(), metadata["pcm_sha256"])
            values = [int.from_bytes(payload[i:i + 3], "little", signed=True) >> 6
                      for i in range(0, len(payload), 3)]
            samples[name] = (values[::2], values[1::2])

        self.assertFalse(any(value for channel in samples["silence"] for value in channel))
        self.assertNotEqual(samples["left-impulse"], samples["right-impulse"])
        for channels in (samples["left-impulse"], samples["right-impulse"]):
            self.assertNotEqual(*channels)
            for signal in channels:
                window = 4800
                chunks = [signal[i:i + window] for i in range(0, len(signal), window)]
                energy = [sum(x * x for x in chunk) for chunk in chunks]
                self.assertGreater(max(energy[:10]), max(energy[-5:]))
                # Check that the time-varying tail decays even if the arithmetic leaves a DC offset.
                ac_energy = [total - sum(chunk) ** 2 / len(chunk) for total, chunk in zip(energy, chunks)]
                self.assertGreater(max(ac_energy[:10]), max(ac_energy[-5:]))
                self.assertFalse(any(value in (-0x20000, 0x1ffff) for value in signal))
        for original, shifted in zip(samples["left-impulse"], samples["predelay-edited-left-impulse"]):
            self.assertFalse(any(shifted[:1152]))
            self.assertEqual(original[:len(shifted) - 1152], shifted[1152:])


if __name__ == "__main__":
    unittest.main()
