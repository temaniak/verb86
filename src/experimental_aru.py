"""Experimental U60/U89 at instruction boundaries, with MC PROM inputs."""

from dataclasses import dataclass
from enum import Enum, auto
from itertools import chain

from .experimental_prom import UnresolvedProm
from .hsp import AruPromClock, MemoryCycle, SAMPLE_MASK, WORDS_PER_SAMPLE, aru_cycles, sample_code

SIGN_BIT = (SAMPLE_MASK + 1) >> 1


class UnresolvedArithmetic(RuntimeError):
    pass


def signed_code(code):
    return (sample_code(code) ^ SIGN_BIT) - SIGN_BIT


class Operation(Enum):
    UNITY = auto()
    SINGLE_MULTIPLY = auto()
    FIRST = auto()
    LAST = auto()


@dataclass(frozen=True)
class AruInstruction:
    operation: Operation
    wa: int
    ra: int
    source_is_accumulator: bool
    xclk: bool
    digit: int = 0
    negate: bool = False
    accumulate: bool = False
    shift: int = 8


@dataclass(frozen=True)
class AruProgram:
    words: tuple
    instructions: tuple
    prom_rows: tuple


def decode_instruction(word, previous, pins, read_register):
    if word.memory_cycle == MemoryCycle.INPUT and not (word.wet_enabled and word.read_strobe):
        raise UnresolvedArithmetic("an input cycle without a WET driver")
    if word.clock_enabled and previous.dp_n:
        operation = Operation.SINGLE_MULTIPLY if word.dp_n else Operation.FIRST
    elif not word.clock_enabled and word.dp_n and not previous.dp_n:
        operation = Operation.LAST
    else:
        raise UnresolvedArithmetic("multiply sequencing beyond the two-word model")

    c, d, a, b = pins  # The trailing digit arrives on B of the following word.
    is_last = operation == Operation.LAST
    bcon = tuple((pin.bcon3, pin.bcon0_n) for pin in pins)
    sc = tuple(pin.sc_n for pin in pins)
    expected_bcon = ((0, 0) if is_last else (1, 1), (0, 0), (0, 0), (0, 0))
    if bcon != expected_bcon:
        raise UnresolvedArithmetic(f"BCON pattern {bcon}")
    if sc != (1, word.short_n, 1, int(operation == Operation.FIRST)):
        raise UnresolvedArithmetic(f"SC/ pattern {sc}")

    f = tuple(pin.f for pin in pins)
    ci = tuple(pin.ci0_n for pin in pins)
    if operation == Operation.SINGLE_MULTIPLY:
        if f == (5, 4, 4, 0) and not any(ci):
            return AruInstruction(Operation.UNITY, word.write_register, read_register,
                                  not a.areg_n, word.transfer_clock)
        if (c.f | d.f | a.f) & ~4 or b.f & ~6 or any(ci):
            raise UnresolvedArithmetic(f"unsupported single precision F={f}, CI0/={ci}")
        magnitude = sum((pin.f >> 2) << i for i, pin in enumerate(pins))
        if not magnitude and b.f != 2:
            raise UnresolvedArithmetic(f"zero single-precision magnitude without unity pins F={f}")
        return AruInstruction(operation, word.write_register, read_register, not a.areg_n,
                              word.transfer_clock, digit=magnitude, negate=bool(b.f & 2),
                              accumulate=not a.areg_n, shift=4)
    if operation == Operation.FIRST:
        if c.f & ~0x05 or (d.f | a.f | b.f) & ~0x04 or any(ci):
            raise UnresolvedArithmetic(f"unsupported first multiply word F={f}, CI0/={ci}")
        low = sum((pin.f >> 2) << i for i, pin in enumerate(pins)) | ((1 ^ (c.f & 1)) << 4)
        return AruInstruction(operation, word.write_register, read_register, not c.areg_n,
                              word.transfer_clock, digit=low)
    if c.f & ~0x06 or (d.f | a.f) & ~0x04 or b.f != 4 or c.ci0_n or a.ci0_n or b.ci0_n:
        raise UnresolvedArithmetic(f"unsupported last multiply word F={f}, CI0/={ci}")
    high = sum((1 ^ (pin.f >> 2)) << (i + 5) for i, pin in enumerate(pins[:3]))
    return AruInstruction(operation, word.write_register, read_register, not c.areg_n,
                          word.transfer_clock, digit=high, negate=bool(d.ci0_n),
                          accumulate=bool(c.f & 2), shift=7 if not d.sc_n else 8)


def compile_aru(program, tables, *, state=0, sc_latch_n=0, previous=None, following=None):
    """Decode the frame, including the pin overlap with its neighboring fetches."""
    if len(program) != WORDS_PER_SAMPLE or not 0 <= state < 8 or sc_latch_n not in (0, 1):
        raise ValueError("An 80-word WCS, ST in 0..7 and a binary SC/ seed are required")
    clock = AruPromClock(tables.control, tables.coefficient, state=state, sc_latch_n=sc_latch_n)
    previous = program if previous is None else previous
    cycles = tuple(aru_cycles(program, previous=previous))
    next_b = cycles[:1] if following is None else (next(aru_cycles(following, previous=program)),)
    pins = []
    used = (set(), set())
    for i, cycle in enumerate(chain(cycles, next_b)):
        if i == len(cycles) and (clock.state, clock.sc_latch_n) != (state, sc_latch_n):
            raise UnresolvedArithmetic("PROM state or SC/ does not repeat at the WCS frame boundary")
        try:
            used[0].add(cycle.control_base | clock.state)
            used[1].add(cycle.coefficient_base | clock.state)
            pins.append(clock.clock_addresses(cycle.control_base, cycle.coefficient_base))
        except UnresolvedProm as error:
            location = f"WCS {cycle.slot:02d}/{cycle.phase}, ST={clock.state}"
            raise UnresolvedArithmetic(f"{location}: {error}") from error

    instructions = []
    for slot, word in enumerate(program):
        c_edge = slot * 4 + 1
        try:
            instructions.append(decode_instruction(
                word, program[slot - 1] if slot else previous[-1],
                pins[c_edge:c_edge + 4], cycles[c_edge].read_register,
            ))
        except UnresolvedArithmetic as error:
            raise UnresolvedArithmetic(f"WCS {slot:02d}: {error}") from error
    return AruProgram(tuple(program), tuple(instructions), tuple(map(frozenset, used)))


class AruUnit:
    """RF, accumulator and transfer state for one independently clocked ARU."""

    def __init__(self, program):
        self.instructions = program.instructions
        self.registers = [0] * 4
        self.accumulator = 0
        self.transfer = 0
        self.pending_dab = 0
        # For a pair crossing the frame boundary, the fixture starts with a cleared operand.
        self.partial = (0, 0) if self.instructions[0].operation == Operation.LAST else None

    def cycle(self, pc, op, path):
        instruction = self.instructions[pc]
        self.registers[instruction.wa] = self.pending_dab
        if instruction.xclk:
            self.transfer = self.accumulator & SAMPLE_MASK
        source = self.accumulator if instruction.source_is_accumulator else self.registers[instruction.ra]
        if instruction.operation == Operation.UNITY:
            self.accumulator = source
        elif instruction.operation == Operation.SINGLE_MULTIPLY:
            self.multiply(self.registers[instruction.ra], instruction.digit, self.accumulator, instruction)
        elif instruction.operation == Operation.FIRST:
            self.partial = (source, instruction.digit)
        else:
            if self.partial is None:
                raise UnresolvedArithmetic(f"WCS {pc:02d}: last multiply word has no latched first word")
            operand, low = self.partial
            gain = low | instruction.digit
            self.multiply(operand, gain, source, instruction)
            self.partial = None
        dab = path.cycle(op.word, delay=op.relative_delay, transfer=self.transfer)
        if dab is None:
            raise UnresolvedArithmetic(f"WCS {pc:02d}: ARU write latch received undriven DAB")
        self.pending_dab = signed_code(dab)
        return dab

    def multiply(self, operand, magnitude, addend, instruction):
        signed = -operand if instruction.negate else operand
        product = signed * magnitude >> instruction.shift
        result = product + addend if instruction.accumulate else product
        self.accumulator = min(SIGN_BIT - 1, max(-SIGN_BIT, result))
