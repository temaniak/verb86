"""Documented digital circuits of HSP Rev. 3, at bus-cycle boundaries."""

from array import array
from dataclasses import dataclass
from enum import Enum, auto

WORDS_PER_SAMPLE = 80
WCS_BYTES = 6 * WORDS_PER_SAMPLE
SAMPLE_MASK = (1 << 18) - 1
# An out-of-band value stored in the emulated RAM when ARU data is unresolved.
UNKNOWN_AUDIO = SAMPLE_MASK + 1
ADDRESS_MASK = (1 << 16) - 1
CONTROL_STATE_SHIFT = 4
CONTROL_SC_MASK = 0x01
CONTROL_PIN_MASK = 0x0e


class MemoryCycle(Enum):
    READ = auto()
    INPUT = auto()
    WRITE = auto()
    TRANSFER = auto()


@dataclass(frozen=True)
class MicroWord:
    """Fields in the order specified by service manual table 4.3."""

    offset: int
    coefficient_n: int
    multiply: int
    io: int
    arithmetic: int

    @property
    def clock_enabled(self):
        return not self.multiply & 0x04

    @property
    def short_n(self):
        return (self.multiply >> 3) & 1

    @property
    def dp_n(self):
        return (self.arithmetic >> 3) & 1

    @property
    def acc_n(self):
        return (self.arithmetic >> 2) & 1

    @property
    def write_register(self):
        return self.arithmetic & 3

    @property
    def transfer_clock(self):
        return not self.arithmetic & 0x10

    @property
    def memory_cycle(self):
        return (
            MemoryCycle.READ,
            MemoryCycle.INPUT,
            MemoryCycle.WRITE,
            MemoryCycle.TRANSFER,
        )[self.arithmetic >> 6]

    @property
    def wet_enabled(self):
        return not self.arithmetic & 0x20

    @property
    def wet_address(self):
        return self.io & 0x1f

    @property
    def read_strobe(self):
        return not self.io & 0x80

    @property
    def write_strobe(self):
        return not self.io & 0x40


def decode_wcs(data):
    if len(data) != WCS_BYTES:
        raise ValueError(f"WCS page requires {WCS_BYTES} bytes, got {len(data)}")
    return tuple(
        MicroWord(low | high << 8, coefficient, multiply, io, arithmetic)
        for low, high, coefficient, multiply, io, arithmetic in zip(
            *(data[lane:lane + WORDS_PER_SAMPLE]
              for lane in range(0, WCS_BYTES, WORDS_PER_SAMPLE))
        )
    )


class CoefficientLatch:
    """U79/U80 (U114/U115 on slave 1), feeding the B/ latch U78/U113."""

    def __init__(self):
        self.held = None

    def select(self, word):
        if word.clock_enabled:
            self.held = word
            return word.coefficient_n & 0x1f, word.multiply & 3
        if self.held is None:
            raise ValueError("CLKEN/ selected U80 before a word was latched")
        # C5/, C6/, C7/, ENACC/, SIGN. The second word does not clock U80.
        pins = (self.held.coefficient_n >> 5) | ((self.held.multiply >> 3) & 0x18)
        return pins, (self.held.multiply >> 4) & 3


def control_prom_address(state, *, dp_n, dp_delayed_n, acc_n, short_n, b_n):
    """U62/U91 inputs A-I in ascending address order, schematic sheet 6."""
    return (0x100 | b_n << 7 | short_n << 6 | acc_n << 5 |
            dp_delayed_n << 4 | dp_n << 3 | state)


def coefficient_prom_address(state, coefficient_pins, dp_dx_n):
    """U77/U112 inputs A1-A9 in ascending address order."""
    return dp_dx_n << 8 | coefficient_pins << 3 | state


@dataclass(frozen=True)
class AruCycle:
    """PROM inputs just before MC, labeled by the word in U63/U92."""

    slot: int
    phase: str
    coefficient_slot: int
    control_base: int
    coefficient_base: int
    read_register: int


def aru_cycles(program, *, previous=None):
    """Trace one 80-word frame in the documented A/B/C/D phase order.

    A/ rising latches DP, its one-word delay, ACC and SHORT. B/ rising then
    latches C, RA and delayed DP in U78/U113. Both use the old inputs on MC.
    """
    previous = program if previous is None else previous
    latch = CoefficientLatch()
    latch.held = next((word for word in reversed(previous) if word.clock_enabled), None)
    if latch.held is None:
        raise ValueError("WCS must contain a coefficient-load cycle")
    previous_pins = latch.select(previous[-1])
    selected = tuple(latch.select(word) for word in program)

    for slot, word in enumerate(program):
        dp_delayed_n = (program[slot - 1] if slot else previous[-1]).dp_n
        for phase in ("B", "C", "D", "A"):
            coefficient_slot = slot - (phase == "B")
            pins, register = selected[coefficient_slot] if coefficient_slot >= 0 else previous_pins
            dp_dx_n = (program[coefficient_slot - 1] if coefficient_slot > 0 else
                       previous[coefficient_slot - 1]).dp_n
            yield AruCycle(
                slot, phase, coefficient_slot % len(program),
                control_prom_address(
                    0, dp_n=word.dp_n, dp_delayed_n=dp_delayed_n, acc_n=word.acc_n,
                    short_n=word.short_n, b_n=(phase != "B"),
                ),
                coefficient_prom_address(0, pins, dp_dx_n), register,
            )


class MissingProms(RuntimeError):
    def __init__(self):
        super().__init__("HSP control PROM 350-04721 and coefficient PROM 350-04722 are missing")


@dataclass(frozen=True)
class AruPins:
    bcon3: int
    bcon0_n: int
    areg_n: int
    sc_n: int
    f: int
    ci0_n: int


class AruPromClock:
    """PROM address, output latches and feedback at one master-clock edge."""

    def __init__(self, control=None, coefficient=None, *, state=None, sc_latch_n=None):
        for contents in (control, coefficient):
            if contents is not None and len(contents) != 512:
                raise ValueError("A 74S472 PROM requires 512 address-ordered bytes")
        self.control = control
        self.coefficient = coefficient
        self.state = state
        self.sc_latch_n = sc_latch_n

    def clock(self, word, coefficient_pins, *, dp_delayed_n, dp_dx_n, b_n):
        if None in (dp_delayed_n, dp_dx_n, b_n):
            raise ValueError("Phase and delayed DP pins require a known starting point")
        return self.clock_addresses(control_prom_address(
            0, dp_n=word.dp_n, dp_delayed_n=dp_delayed_n, acc_n=word.acc_n,
            short_n=word.short_n, b_n=b_n,
        ), coefficient_prom_address(0, coefficient_pins, dp_dx_n))

    def clock_addresses(self, control_base, coefficient_base):
        if self.control is None or self.coefficient is None:
            raise MissingProms()
        if self.state is None or self.sc_latch_n is None:
            raise ValueError("PROM state and SC latch require a known starting point")

        control = self.control[control_base | self.state]
        coefficient = self.coefficient[coefficient_base | self.state]
        # Sheet 6 routes U62 pin 6 to U76 D5, then through D6 to SC/.
        # U62 pins 7, 8, 9 drive BCON3, BCON0/, AREG/, and 11–13 feed ST.
        pins = AruPins((control >> 1) & 1, (control >> 2) & 1, (control >> 3) & 1,
                      self.sc_latch_n, coefficient & 7, (coefficient >> 3) & 1)
        self.state = (control >> CONTROL_STATE_SHIFT) & 7
        self.sc_latch_n = control & CONTROL_SC_MASK
        return pins


def sample_code(value):
    if not 0 <= value <= SAMPLE_MASK:
        raise ValueError(f"DAB/WET sample outside 18 bits: {value}")
    return value


def bus_code(value):
    return value if value == UNKNOWN_AUDIO else sample_code(value)


class DelayRam:
    """MMU/DAM operations with an already-decoded relative delay."""

    def __init__(self):
        self.position = 0
        self.words = array("I", [0]) * (ADDRESS_MASK + 1)

    def address(self, delay):
        return (self.position - delay) & ADDRESS_MASK

    def read(self, delay):
        return self.words[self.address(delay)]

    def write(self, delay, value):
        self.words[self.address(delay)] = bus_code(value)

    def end_sample(self):
        self.position = (self.position + 1) & ADDRESS_MASK


class WetBus:
    """Shared 18-bit WET bus and the per-slave DAB output latches."""

    def __init__(self):
        self.inputs = (0, 0)
        self.outputs = [0] * 4
        self.latches = [0, 0]
        self.xreg_in = self.xreg_out = 0

    def read(self, address):
        if 0x10 <= address <= 0x11:
            return self.latches[address - 0x10]
        if 0x1c <= address <= 0x1d:
            return sample_code(self.inputs[address - 0x1c])
        if address == 0x1f:
            return sample_code(self.xreg_in)
        raise ValueError(f"WET read {address:#04x} outside the one-board model")

    def capture(self, slave, dab):
        self.latches[slave] = bus_code(dab)

    def write(self, slave, address):
        value = self.latches[slave]
        if 0x18 <= address <= 0x1b:
            self.outputs[address - 0x18] = value
        elif address == 0x1e:
            self.xreg_out = value
        else:
            raise ValueError(f"WET write {address:#04x} outside the one-board model")


class DabPath:
    def __init__(self, slave, wet):
        self.slave = slave
        self.wet = wet
        self.dam = DelayRam()

    def cycle(self, word, *, delay=0, transfer=None):
        """Drive a bus cycle with externally supplied transfer-register data.

        The caller supplies the aligned, decoded MMU delay. The return value
        is the DAB value, or None when no source drives it.
        """
        memory = word.memory_cycle
        dab = None
        if memory == MemoryCycle.READ:
            dab = self.dam.read(delay)
        elif memory in (MemoryCycle.WRITE, MemoryCycle.TRANSFER):
            if transfer is None:
                raise ValueError("ARU transfer register unavailable")
            dab = bus_code(transfer)
            if memory == MemoryCycle.WRITE:
                self.dam.write(delay, dab)

        if word.wet_enabled and word.read_strobe:
            if memory != MemoryCycle.INPUT:
                raise ValueError("WET read with a second DAB driver")
            dab = self.wet.read(word.wet_address)
        if word.write_strobe:
            if word.wet_enabled:
                self.wet.write(self.slave, word.wet_address)
            elif dab is not None:
                self.wet.capture(self.slave, dab)
        return dab


@dataclass(frozen=True)
class BusSlot:
    word: MicroWord
    relative_delay: int


def bus_slots(program, *, next_word=None):
    """Align I/O and memory strobes to the MMU offset from the following fetch.

    On sheets 4/5 and 8/9, U82/U117 latch the previous D1/ word at D. The
    MMU has already captured the new offset on B/. The canonical relative
    address convention maps the stock ffff write offset to delay zero.
    """
    next_word = program[0] if next_word is None else next_word
    return tuple(BusSlot(word, ADDRESS_MASK ^ following.offset)
                 for word, following in zip(program, (*program[1:], next_word)))


class HspBoard:
    """Run two WCS streams through local DAB and the shared WET bus."""

    def __init__(self, programs, *, aru_units=None):
        if len(programs) != 2 or any(len(program) != WORDS_PER_SAMPLE for program in programs):
            raise ValueError("One HSP board needs two 80-word WCS pages")
        if aru_units is not None and len(aru_units) != len(programs):
            raise ValueError("Each WCS page needs its own ARU")
        self.aru_units = aru_units
        self.wet = WetBus()
        if aru_units is None:
            self.wet.latches[:] = [UNKNOWN_AUDIO] * 2
            self.wet.outputs[:] = [UNKNOWN_AUDIO] * 4
        self.dab = (DabPath(0, self.wet), DabPath(1, self.wet))
        self.set_programs(programs)

    def set_programs(self, programs, *, following=None):
        """Replace WCS fetches while preserving the running WET, ARU and DAM state."""
        following = programs if following is None else following
        if len(programs) != 2 or len(following) != 2 or any(
            len(page) != WORDS_PER_SAMPLE for page in (*programs, *following)
        ):
            raise ValueError("One HSP board needs two 80-word WCS pages per frame")
        aligned = tuple(bus_slots(program, next_word=next_page[0])
                        for program, next_page in zip(programs, following))
        slots = tuple(map(self.slot_order, enumerate(zip(*aligned))))
        self.programs, self.slots = aligned, slots

    @staticmethod
    def slot_order(indexed_pair):
        pc, pair = indexed_pair
        owners = [i for i, op in enumerate(pair) if op.word.wet_enabled and
                  (op.word.read_strobe or op.word.write_strobe)]
        if len(owners) > 1:
            raise ValueError(f"WET bus contention at WCS slot {pc}")
        # Read a shared WET latch before a local capture on the same slot.
        order = (1, 0) if owners == [1] else (0, 1)
        return tuple((slave, pair[slave]) for slave in order)

    def frame(self, inputs, *, transfer=None, observe=None):
        if self.aru_units is not None and transfer is not None:
            raise ValueError("External transfer data would override the executing ARU")
        self.wet.inputs = tuple(map(sample_code, inputs))
        if len(self.wet.inputs) != 2:
            raise ValueError("The A/D pair needs two sample codes")
        for pc, pair in enumerate(self.slots):
            for slave, op in pair:
                path = self.dab[slave]
                if self.aru_units is not None:
                    result = self.aru_units[slave].cycle(pc, op, path)
                else:
                    value = UNKNOWN_AUDIO
                    if transfer is not None and op.word.memory_cycle in (
                        MemoryCycle.WRITE, MemoryCycle.TRANSFER,
                    ):
                        value = transfer(slave, pc)
                    result = path.cycle(op.word, delay=op.relative_delay, transfer=value)
                if observe is not None:
                    observe(slave, pc, result)
        for dab in self.dab:
            dab.dam.end_sample()
        return tuple(self.wet.outputs[:2])
