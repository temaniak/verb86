from hashlib import sha256
import os
from pathlib import Path
import unittest
from zipfile import ZipFile

from src.double_delay import (
    MissingArithmetic, RENDER_FRAMES, STIMULI, dam_marker_reads, enter_audio_frame, wet_schedule,
)
from src.hsp import (
    AruPins,
    AruPromClock,
    CoefficientLatch,
    DabPath,
    HspBoard,
    MemoryCycle,
    MicroWord,
    UNKNOWN_AUDIO,
    WetBus,
    bus_slots,
    coefficient_prom_address,
    control_prom_address,
    decode_wcs,
)

ROOT = Path(__file__).resolve().parents[1]
ARCHIVE = ROOT / "roms" / "480L-v410.zip"
PRESET_DIRECTORY = os.environ.get("LEXICON_PRESET_DIRECTORY")


def signed_sample(pcm):
    return (pcm - (1 << 24) if pcm & (1 << 23) else pcm) >> 6


class WiringTests(unittest.TestCase):
    def test_prom_address_pin_order(self):
        self.assertEqual(control_prom_address(5, dp_n=0, dp_delayed_n=1,
                                              acc_n=0, short_n=1, b_n=1), 0x1d5)
        self.assertEqual(coefficient_prom_address(3, 0x15, 0), 0xab)
        self.assertEqual(coefficient_prom_address(3, 0x15, 1), 0x1ab)

    def test_coefficient_register_mux(self):
        # Service manual 5.5 scope stimulus, with C3=C4=0 during the high part.
        for first_byte, expected in ((0xaa, (0x0a, 0x05)), (0x55, (0x15, 0x02))):
            with self.subTest(first_byte=first_byte):
                mux = CoefficientLatch()
                low = MicroWord(0, first_byte, 0x29, 0xe0, 0xf3)
                high = MicroWord(0, 0x00, 0xcf, 0xe0, 0xfb)
                self.assertEqual(mux.select(low), (expected[0], 1))
                self.assertEqual(mux.select(high), (expected[1], 2))

    def test_prom_output_latches_and_feedback(self):
        # Synthetic rows exercise only the schematic's wire and latch ordering.
        control = bytearray(512)
        coefficient = bytearray(512)
        control[0x1d5] = 0x6a
        coefficient[0xad] = 0x0b
        control[0x1d6] = 0x13
        coefficient[0xae] = 0x06
        latch = AruPromClock(control, coefficient, state=5, sc_latch_n=1)
        word = MicroWord(0, 0x55, 0xfb, 0xe0, 0xf3)
        first = latch.clock(word, 0x15, dp_delayed_n=1, dp_dx_n=0, b_n=1)
        second = latch.clock(word, 0x15, dp_delayed_n=1, dp_dx_n=0, b_n=1)
        self.assertEqual(first, AruPins(1, 0, 1, 1, 3, 1))
        self.assertEqual(second, AruPins(1, 0, 0, 0, 6, 0))
        self.assertEqual(latch.state, 1)
        self.assertEqual(latch.sc_latch_n, 1)

    def test_offset_byte_order_and_strobes(self):
        program = decode_wcs(b"".join(bytes([x]) * 80 for x in
                                      (0x34, 0x12, 0x55, 0xfb, 0x7f, 0x5f)))
        self.assertEqual(len(program), 80)
        word = program[0]
        self.assertEqual(word.offset, 0x1234)
        self.assertEqual(word.memory_cycle, MemoryCycle.INPUT)
        self.assertTrue(word.wet_enabled and word.read_strobe)
        self.assertFalse(word.write_strobe)
        self.assertEqual(word.wet_address, 0x1f)
        with self.assertRaises(ValueError):
            decode_wcs(bytes(479))

    def test_shared_bus_routes_stereo_and_rejects_contention(self):
        bus = WetBus()
        bus.inputs = (0x10000, 0x08000)
        self.assertEqual((bus.read(0x1c), bus.read(0x1d)), bus.inputs)
        bus.capture(0, bus.inputs[0])
        bus.capture(1, bus.inputs[1])
        self.assertEqual((bus.read(0x10), bus.read(0x11)), bus.inputs)
        bus.write(0, 0x18)
        bus.write(1, 0x19)
        self.assertEqual(tuple(bus.outputs[:2]), bus.inputs)
        read = MicroWord(0, 0x1f, 0xcb, 0x7c, 0x5f)
        with self.assertRaisesRegex(ValueError, "conflicting WET"):
            wet_schedule(((read,), (read,)))


@unittest.skipUnless(ARCHIVE.is_file(), "Local diagnostic cartridge archive is required")
class DiagnosticTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        with ZipFile(ARCHIVE) as archive:
            cls.cartridge = archive.read("480L_DIAG_27256")

    def program(self, address):
        offset = address - 0x10000
        return decode_wcs(self.cartridge[offset:offset + 480])

    def test_zero_delay_xreg_bus_segments(self):
        program = self.program(0x165b0)
        wet = WetBus()
        dab = DabPath(0, wet)
        for pin_value in (0xaaaa40, 0x555580):
            with self.subTest(pin_value=pin_value):
                expected = pin_value >> 6
                wet.xreg_in = expected
                self.assertEqual(dab.cycle(program[79]), expected)
                self.assertTrue(program[1].transfer_clock)
                # Drive the ARU transfer pins with the cartridge's expected value.
                dab.cycle(program[1], transfer=expected)
                wet.xreg_in = 0
                dab.cycle(program[2], transfer=0)
                self.assertEqual(wet.xreg_out, expected)

    def test_cartridge_dp_bytes_and_reference_values(self):
        for address, coefficient, output in (
            (0x167ba, 0xaa, (0xc3ff80, 0x3c0000)),
            (0x169c4, 0x55, (0xe1ffc0, 0x1e0000)),
        ):
            with self.subTest(address=hex(address)):
                first, second = self.program(address)[:2]
                self.assertEqual((first.dp_n, second.dp_n), (0, 1))
                self.assertEqual((first.clock_enabled, second.clock_enabled), (True, False))
                self.assertEqual(first.coefficient_n, coefficient ^ 0xff)
                mux = CoefficientLatch()
                self.assertEqual(mux.select(first)[0], first.coefficient_n & 0x1f)
                self.assertEqual(mux.select(second)[0], 0x18 | (first.coefficient_n >> 5))
                # Both signed XREG comparison pairs in the cartridge agree with this formula.
                # The formula is a reference for these vectors and does not drive DabPath.
                result = [signed_sample(x) * coefficient // 256 for x in (0xa5a540, 0x5a5a80)]
                self.assertEqual(result, list(map(signed_sample, output)))

    def test_cartridge_full_delay_half_gain_reference(self):
        # The 68008 checks all 18 bits at 0x13108 and 0x13262 in the V4.00 cartridge.
        for value, expected in ((0xaaaa40, 0xd55500), (0x555580, 0x2aaac0)):
            self.assertEqual(signed_sample(value) // 2, signed_sample(expected))

    def test_mmu_position_and_dam_keep_previous_samples(self):
        program = self.program(0x16bce)
        read, write = program[1:3]
        self.assertEqual((read.memory_cycle, write.memory_cycle),
                         (MemoryCycle.READ, MemoryCycle.WRITE))
        old, new = 0xaaaa40 >> 6, 0x555580 >> 6
        # Match the diagnostic's two fill/switch patterns at the MMU/DAM boundary.
        for first, replacement in ((old, new), (new, old)):
            dab = DabPath(0, WetBus())
            for _ in range(65536):
                dab.cycle(write, transfer=first)
                dab.dam.end_sample()
            self.assertEqual(dab.dam.position, 0)
            dab.cycle(write, transfer=replacement)
            dab.dam.end_sample()
            self.assertEqual(dab.cycle(read, delay=1), replacement)
            self.assertEqual(dab.cycle(read), first)
            self.assertEqual(dab.dam.address(2), 0xffff)

    def test_all_pass_dam_read_uses_the_next_wcs_offset(self):
        program = self.program(0x16dd8)
        slots = bus_slots(program)
        read, write = slots[79], slots[2]
        self.assertEqual((read.word.memory_cycle, write.word.memory_cycle),
                         (MemoryCycle.READ, MemoryCycle.WRITE))
        self.assertEqual((read.word.offset, program[0].offset), (0xffff, 0xfffe))
        dab = DabPath(0, WetBus())
        marker = 0xa5a540 >> 6
        dab.cycle(write.word, delay=write.relative_delay, transfer=marker)
        self.assertEqual(dab.cycle(read.word, delay=read.relative_delay), 0)
        dab.dam.end_sample()
        self.assertEqual(dab.cycle(read.word, delay=read.relative_delay), marker)

    def test_two_in_four_out_at_the_wet_bus_boundary(self):
        program = self.program(0x171ec)
        wet = WetBus()
        wet.inputs = (0x12345, 0x23456)
        dab = DabPath(0, wet)
        for read, capture, output, channel in ((79, 1, (2, 4), 0), (45, 47, (48, 50), 1)):
            self.assertEqual(dab.cycle(program[read]), wet.inputs[channel])
            self.assertTrue(program[capture].transfer_clock)
            # The service test specifies unity gain at the ARU boundary.
            dab.cycle(program[capture], transfer=wet.inputs[channel])
            for pc in output:
                dab.cycle(program[pc], transfer=0)
        left, right = wet.inputs
        self.assertEqual(wet.outputs, [right, right, left, left])


@unittest.skipUnless(PRESET_DIRECTORY, "Set LEXICON_PRESET_DIRECTORY to a Ghidra run directory")
class PresetTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.directory = Path(PRESET_DIRECTORY)
        cls.pages = [(cls.directory / f"hsp{i}.wcs").read_bytes() for i in range(2)]
        cls.programs = [decode_wcs(page) for page in cls.pages]

    def test_both_factory_pages_after_command_4(self):
        self.assertEqual([sha256(page).hexdigest() for page in self.pages], [
            "2ab8475c3fc12f8b9ad0604ce85e757c2f7393ee076850b50b9068c31cc8d16a",
            "b2340f0482b3568c18440b84d14521367f3455992df033919b0b15ef68739690",
        ])
        log = (self.directory / "preset.log").read_text()
        self.assertIn("Factory 6.2 index=52, algorithm=3, status=4, slaves=2, mode=0", log)
        for i in range(2):
            self.assertIn(f"HSP{i} command 01 rotation=42", log)
            self.assertIn(f"HSP{i} command 04\nHSP{i} PGSEL <- 1\nHSP{i} PGSEL <- 0", log)
        for address in (0x165b0, 0x167ba, 0x169c4, 0x16bce):
            self.assertIn(f"Diagnostic cartridge {address:06x} -> 480 verified WCS bytes", log)
        self.assertEqual(self.programs[0][56].offset, 0xfb1b)
        self.assertEqual(self.programs[1][58].offset, 0xf9fb)

    def test_original_wet_schedule_and_dp_counts(self):
        events = wet_schedule(self.programs)
        self.assertIn((41, 0, "read", 0x1c), events)
        self.assertIn((43, 1, "read", 0x1d), events)
        self.assertIn((37, 0, "write", 0x18), events)
        self.assertIn((39, 1, "write", 0x19), events)
        self.assertTrue(any(event[1:] == (0, "read", 0x11) for event in events))
        self.assertTrue(any(event[1:] == (1, "read", 0x10) for event in events))
        self.assertEqual([sum(not word.dp_n for word in program) for program in self.programs],
                         [12, 12])
        self.assertTrue(all(word.short_n for program in self.programs for word in program))

    def test_silence_and_impulse_stop_at_first_arithmetic_cycle(self):
        for name, input_codes in STIMULI:
            with self.subTest(name=name), self.assertRaises(MissingArithmetic) as caught:
                enter_audio_frame(self.programs, WetBus(), input_codes)
            self.assertEqual([entry[2] for entry in caught.exception.requests], [0x1f, 0x1f])

    def test_silence_and_impulses_reach_original_adc_reads(self):
        for name, inputs in STIMULI:
            for attempt in range(2):
                with self.subTest(name=name, attempt=attempt):
                    board = HspBoard(self.programs)
                    observed = {}

                    def observe(slave, slot, value):
                        if (slave, slot) in ((0, 41), (1, 43)):
                            observed[slave] = value

                    self.assertEqual(board.frame(inputs, observe=observe), (UNKNOWN_AUDIO,) * 2)
                    self.assertEqual(observed, dict(enumerate(inputs)))
                    self.assertEqual(board.frame((0, 0), observe=observe), (UNKNOWN_AUDIO,) * 2)
                    self.assertEqual(observed, {0: 0, 1: 0})

    def test_live_left_delay_shifts_only_one_dam_read(self):
        paths = [self.directory / f"hsp{i}-delay.wcs" for i in range(2)]
        if not all(path.exists() for path in paths):
            self.skipTest("Run tools/run_preset.sh 1 32 to exercise the live edit")
        edited = [path.read_bytes() for path in paths]
        self.assertEqual(edited[1], self.pages[1])
        changed = [i for i, (a, b) in enumerate(zip(self.pages[0], edited[0])) if a != b]
        self.assertEqual(changed, [56, 80 + 56])
        self.assertEqual(decode_wcs(edited[0])[56].offset, 0xfa9b)
        self.assertIn("Live Delay 1 L: 0139 -> 0159", (self.directory / "preset.log").read_text())
        expected = [
            [(1252, 55), (14424, 53)],
            [(1540, 57), (28848, 55)],
            [(1380, 55), (14424, 53)],
            [(1540, 57), (28848, 55)],
        ]
        programs = [*self.programs, *map(decode_wcs, edited)]
        self.assertEqual([dam_marker_reads(page, RENDER_FRAMES) for page in programs], expected)


if __name__ == "__main__":
    unittest.main()
