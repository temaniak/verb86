"""Emit private arm64 C++ specializations from prepared SLEIGH translations."""

import argparse
from collections import Counter
from dataclasses import dataclass
import json
from pathlib import Path
import struct


NONE, CONSTANT, REGISTER, UNIQUE, MEMORY, OTHER = range(6)
COPY, LOAD, STORE, BRANCH, CBRANCH, BRANCHIND, CALL, CALLIND, CALLOTHER, RETURN = range(1, 11)


class UnsupportedOperation(Exception):
    pass


class Binary:
    def __init__(self, path, marker):
        self.payload = path.read_bytes()
        self.cursor = 0
        if self.take(4) != marker:
            raise ValueError(f"{path.name} has an unexpected format")

    def take(self, size):
        end = self.cursor + size
        if end > len(self.payload):
            raise ValueError("Truncated prepared P-code")
        result = self.payload[self.cursor:end]
        self.cursor = end
        return result

    def integer(self, size):
        return int.from_bytes(self.take(size), "big")


@dataclass(frozen=True)
class Operand:
    space: int = NONE
    width: int = 0
    offset: int = 0

    def signed(self):
        bits = self.width * 8
        return (self.offset ^ (1 << (bits - 1))) - (1 << (bits - 1))


@dataclass(frozen=True)
class Op:
    code: int
    userop: int
    out: Operand
    first: Operand
    second: Operand
    third: Operand


def read_operand(stream):
    space = stream.integer(1)
    if space == NONE:
        return Operand()
    width = stream.integer(1)
    offset = stream.integer(8)
    if not 1 <= width <= 8 or not CONSTANT <= space <= OTHER:
        raise ValueError("Invalid prepared operand")
    if space == CONSTANT:
        offset &= (1 << (8 * width)) - 1
    return Operand(space, width, offset)


def read_instructions(prepared, name):
    stream = Binary(prepared / f"{name}.pcode", b"L4P1")
    for _ in range(stream.integer(4)):
        pc = stream.integer(4)
        code = stream.take(stream.integer(1))
        ops = []
        for _ in range(stream.integer(2)):
            opcode, userop = stream.take(2)
            ops.append(Op(opcode, userop, *(read_operand(stream) for _ in range(4))))
        yield pc, code, ops
    if stream.cursor != len(stream.payload):
        raise ValueError("Trailing bytes in prepared P-code")


def memory_space(prepared, name, little):
    state = Binary(prepared / f"{name}.state", b"L481")
    if state.integer(1) != little:
        raise ValueError(f"{name} has an unexpected byte order")
    state.take(4 + 8 + 8 + 4 + 4)  # PC, instruction and IRQ counts, PC register offset and width.
    return state.integer(4)


def translation_hash(ops):
    data = bytearray()
    for op in ops:
        data.extend((op.code, op.userop))
        for operand in (op.out, op.first, op.second, op.third):
            data.extend((operand.space, operand.width))
            data.extend(struct.pack("<Q", operand.offset))
    digest = 14695981039346656037
    for value in data:
        digest = ((digest ^ value) * 1099511628211) & ((1 << 64) - 1)
    return digest


def operand_read(operand, little):
    order = ", true" if little else ""
    if operand.space == CONSTANT:
        return f"0x{operand.offset:x}ull"
    if operand.space in (REGISTER, UNIQUE):
        location = "regs" if operand.space == REGISTER else "scratch"
        return f"get<{operand.width}{order}>({location} + {operand.offset})"
    if operand.space == MEMORY and operand.width <= 4 and operand.offset <= 0xffffffff:
        return f"load<{operand.width}{order}>(state, 0x{operand.offset:x}u)"
    raise UnsupportedOperation("read space")


def operand_write(operand, value, little):
    order = ", true" if little else ""
    if operand.space in (REGISTER, UNIQUE):
        location = "regs" if operand.space == REGISTER else "scratch"
        return f"put<{operand.width}{order}>({location} + {operand.offset}, {value});"
    if operand.space == MEMORY and operand.width <= 4 and operand.offset <= 0xffffffff:
        return f"store<{operand.width}{order}>(state, 0x{operand.offset:x}u, {value});"
    raise UnsupportedOperation("write space")


ARITHMETIC = {
    11: "a == b", 12: "a != b", 13: "{sa} < {sb}", 14: "{sa} <= {sb}",
    15: "a < b", 16: "a <= b", 18: "{sa}", 19: "a + b", 20: "a - b",
    21: "((a + b) & mask<{width}>) < a",
    22: "signedValue<{width}>(~(a ^ b) & (a ^ (a + b))) < 0",
    23: "signedValue<{width}>((a ^ b) & (a ^ (a - b))) < 0",
    24: "0ull - a", 25: "~a", 26: "a ^ b", 27: "a & b", 28: "a | b",
    29: "b < {bits} ? a << b : 0ull", 30: "b < {bits} ? a >> b : 0ull",
    31: "{sa} >> (b < {bits} ? b : {bits} - 1)", 32: "a * b",
    37: "a == 0", 38: "a ^ b", 39: "a & b", 40: "a | b",
    62: "(a << {piece_shift}) | b", 63: "a >> (8 * b & 63)",
    72: "std::popcount(a)", 73: "std::countl_zero(a) - (64 - {bits})",
}


def operation(op, index, length, space, labels, little):
    def read(operand):
        return operand_read(operand, little)

    def write(operand, value):
        return operand_write(operand, value, little)

    if op.code in (COPY, 17):
        return [write(op.out, read(op.first))]
    if op.code == LOAD or op.code == STORE:
        if op.first.space != CONSTANT or op.first.offset != space:
            raise UnsupportedOperation("other address space")
        address = f"static_cast<std::uint32_t>({read(op.second)})"
        width = op.out.width if op.code == LOAD else op.third.width
        order = ", true" if little else ""
        if not 1 <= width <= 4:
            raise UnsupportedOperation("wide mapped operand")
        if op.code == LOAD:
            return [write(op.out, f"load<{width}{order}>(state, {address})")]
        return [f"store<{width}{order}>(state, {address}, {read(op.third)});"]
    if op.code in (BRANCH, CBRANCH, CALL):
        if op.first.space == CONSTANT:
            target = index + op.first.signed()
            if not index < target <= length:
                raise UnsupportedOperation("non-forward internal branch")
            labels.add(target)
            statement = f"goto op_{target};"
        elif op.first.space == MEMORY:
            statement = f"return 0x{op.first.offset:x}u;"
        else:
            raise UnsupportedOperation("direct branch space")
        if op.code == CBRANCH:
            statement = f"if ({read(op.second)} != 0) {statement}"
        return [statement]
    if op.code in (BRANCHIND, CALLIND, RETURN):
        return [f"return static_cast<std::uint32_t>({read(op.first)});"]
    if op.code == CALLOTHER and little:
        if op.userop == 1:
            return ["*state.interruptibleAt = *state.instructions + 2;"]
        if op.userop == 2:
            return ["*state.interruptibleAt = INT64_MAX;"]
        if op.userop == 3:
            return []
    if op.code in ARITHMETIC:
        width = op.first.width
        expression = ARITHMETIC[op.code].format(width=width, bits=8 * width, sa=f"signedValue<{width}>(a)",
                                               sb=f"signedValue<{width}>(b)", piece_shift=(8 * op.second.width) & 63)
        body = [f"const std::uint64_t a = {read(op.first)};"]
        if op.second.space != NONE:
            body.append(f"const std::uint64_t b = {read(op.second)};")
        body.append(write(op.out, expression))
        return body
    raise UnsupportedOperation(f"P-code {op.code}")


def compile_instruction(symbol, pc, code, ops, space, little):
    labels = set()
    statements = [operation(op, index, len(ops), space, labels, little) for index, op in enumerate(ops)]
    source = [f"std::uint32_t {symbol}(State& state) noexcept {{",
              "    [[maybe_unused]] auto* __restrict regs = state.registers;",
              "    [[maybe_unused]] auto* __restrict scratch = state.scratch;"]
    for index, lines in enumerate(statements):
        if index in labels:
            source.append(f"op_{index}:")
        source.append("    {")
        source.extend(f"        {line}" for line in lines)
        source.append("    }")
    if len(ops) in labels:
        source.append(f"op_{len(ops)}:")
    source.extend((f"    return 0x{pc + len(code):x}u;", "}"))
    bytes_literal = ", ".join(f"0x{value:02x}" for value in code)
    row = f"    {{0x{pc:x}u, {len(code)}u, {{{bytes_literal}}}, 0x{translation_hash(ops):016x}ull, {symbol}}},"
    return source, row


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("preparation", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--counts", type=Path, action="append", required=True)
    parser.add_argument("--cpu", choices=("host", "z80"), default="host")
    parser.add_argument("--max-addresses", type=int, default=4096)
    args = parser.parse_args(argv)
    prepared = Path(json.loads(args.preparation.read_text())["prepared"])
    little = args.cpu == "z80"
    cpu_names = ("z80-0", "z80-1") if little else ("host",)
    counts = Counter()
    for path in args.counts:
        counts.update({int(pc): n for pc, n in json.loads(path.read_text()).items()})
    selected = {pc for pc, _ in counts.most_common(args.max_addresses)}
    source = ['#include "pcode_aot.hpp"', "", "namespace lex480::aot {", "namespace {"]
    entries, covered, skipped, seen = [], set(), Counter(), set()
    for name in cpu_names:
        space = memory_space(prepared, name, little)
        for pc, code, ops in read_instructions(prepared, name):
            if pc not in selected:
                continue
            variant = pc, code, translation_hash(ops)
            if variant in seen:
                continue
            seen.add(variant)
            try:
                function, row = compile_instruction(f"insn_{pc:x}_{len(entries)}", pc, code, ops, space, little)
            except UnsupportedOperation as error:
                skipped[str(error)] += 1
                continue
            source += ["", *function]
            entries.append(row)
            covered.add(pc)
    if not entries:
        parser.error("No profiled instructions could be specialized")
    source += ["", "constexpr Instruction entries[] = {", *entries, "};", "} // namespace", "",
               f"const Instruction* {args.cpu}Instructions(std::size_t& count) {{",
               "    count = sizeof(entries) / sizeof(entries[0]);", "    return entries;", "}", "}"]
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text("\n".join(source) + "\n")
    summary = {"entries": len(entries), "addresses": len(covered), "profiled_addresses": len(counts),
               "profiled_instructions": sum(counts.values()), "instructions_at_compiled_addresses":
               sum(counts[pc] for pc in covered), "skipped_variants": skipped}
    args.output.with_suffix(".json").write_text(json.dumps(summary, indent=2) + "\n")
    print(json.dumps(summary))


if __name__ == "__main__":
    main()
