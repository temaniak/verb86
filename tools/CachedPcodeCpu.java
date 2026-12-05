// Execute Ghidra's SLEIGH p-code with byte-backed RAM/registers and a
// per-address decode cache. Interconnect, interrupt delivery and clocks live
// in TracePreset. The cache key includes the actual instruction bytes in RAM.
import ghidra.app.plugin.processors.sleigh.SleighLanguage;
import ghidra.app.util.PseudoInstruction;
import ghidra.program.model.lang.ProcessorContextImpl;
import ghidra.program.model.lang.RegisterValue;
import ghidra.program.model.mem.ByteMemBufferImpl;
import ghidra.program.model.pcode.PcodeOp;
import ghidra.program.model.pcode.Varnode;

import java.io.DataOutputStream;
import java.io.IOException;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.BitSet;
import java.util.HashMap;
import java.util.Map;
import java.util.TreeSet;

import static ghidra.program.model.pcode.PcodeOp.*;

final class CachedPcodeCpu {
    interface Bus {
        void read(int address, int size);
        void write(int address, int size, int value);
        boolean userop(String name);
    }

    private static final int MAX_OPERAND = Long.BYTES;
    private enum Space { CONSTANT, REGISTER, UNIQUE, MEMORY, OTHER }
    private record Operand(Space space, long offset, int width) { }
    private record Op(int code, Operand out, Operand first, Operand second, Operand third, String userop) { }
    private record Instruction(int signature, int length, byte[] extension, Op[] ops) { }
    private record Prepared(byte[] bytes, Op[] ops) { }

    private final SleighLanguage language;
    private final ProcessorContextImpl context;
    private final Instruction[] cache;
    private final byte[] memory;
    private final byte[] registers;
    private final Bus bus;
    private final int counterRegister;
    private final int counterSize;
    private final int memorySpace;
    private final int z80PortSpace;
    private final int maxInstruction;
    private final boolean littleEndian;
    private byte[] unique = new byte[128];
    private int pc;
    private boolean measure;
    private long decodeNanos;
    private long decodes;
    private Map<Integer, ArrayList<Prepared>> prepared;
    private BitSet executedZ80;
    private BitSet writtenZ80;

    CachedPcodeCpu(SleighLanguage language, RegisterValue context, byte[] memory, byte[] registers, int pc, Bus bus) {
        this.language = language;
        this.context = new ProcessorContextImpl(language);
        if (context != null) this.context.setRegisterValue(context);
        this.memory = memory;
        this.registers = registers;
        this.bus = bus;
        cache = new Instruction[memory.length];
        littleEndian = !language.isBigEndian();
        maxInstruction = littleEndian ? 4 : language.getMaximumInstructionLength().orElse(22);
        counterRegister = (int)language.getProgramCounter().getOffset();
        counterSize = language.getProgramCounter().getMinimumByteSize();
        memorySpace = language.getDefaultSpace().getSpaceID();
        var ports = littleEndian ? language.getAddressFactory().getAddressSpace("io") : null;
        z80PortSpace = ports == null ? -1 : ports.getSpaceID();
        jump(pc);
    }

    int pc() { return pc; }
    void measureDecoding() { measure = true; }
    long decodeNanos() { return decodeNanos; }
    long decodeCount() { return decodes; }

    void startPreparation() {
        startPreparation(true);
    }

    void startPreparation(boolean scanZ80) {
        prepared = new java.util.TreeMap<>();
        if (littleEndian) {
            executedZ80 = new BitSet();
            writtenZ80 = new BitSet();
            if (scanZ80) prepareRange(0, 0x1d00, 1);
        }
    }

    boolean preparing() {
        return prepared != null;
    }

    void writeStart(DataOutputStream out, long instructions, long interruptibleAt, String[] names)
            throws IOException {
        out.writeInt(0x4c343831); // L481, prepared CPU state format version 1.
        out.writeBoolean(littleEndian);
        out.writeInt(pc);
        out.writeLong(instructions);
        out.writeLong(interruptibleAt);
        out.writeInt(counterRegister);
        out.writeInt(counterSize);
        out.writeInt(memorySpace);
        out.writeInt(names.length);
        for (String name : names) {
            var register = language.getRegister(name);
            out.writeUTF(name);
            out.writeInt(register.getOffset());
            out.writeInt(register.getMinimumByteSize());
        }
        out.writeInt(registers.length);
        out.write(registers);
        out.writeInt(memory.length);
        out.write(memory);
    }

    private static void writeOperand(DataOutputStream out, Operand operand) throws IOException {
        out.writeByte(operand == null ? 0 : operand.space.ordinal() + 1);
        if (operand != null) {
            out.writeByte(operand.width);
            out.writeLong(operand.offset);
        }
    }

    private static int useropCode(String name) {
        if (name == null) return 0;
        return switch (name) {
            case "enableMaskableInterrupts" -> 1;
            case "disableMaskableInterrupts" -> 2;
            case "setInterruptMode" -> 3;
            default -> 255;
        };
    }

    void writeCode(DataOutputStream out) throws IOException {
        if (littleEndian) {
            prepareWrittenZ80Immediates();
            // Writable operands of the original Pitch object.
            if (value(0xb15, 4) == 0x63746970) {
                int saved = pc;
                try {
                    for (int operand : new int[]{0xd7e, 0xd80, 0xf2a, 0xf2c, 0xfe7, 0xfe9}) {
                        byte original = memory[operand];
                        pc = operand - 1;
                        try {
                            for (int n = 0; n < 256; n++) {
                                memory[operand] = (byte)n;
                                decode(value(pc, 4));
                            }
                        } finally {
                            memory[operand] = original;
                        }
                    }
                } finally {
                    pc = saved;
                }
            }
        } else {
            // ROM pages reached in the exercise also cover nearby branch alternatives.
            int[] pages = prepared.keySet().stream().mapToInt(address -> address & ~0xff).distinct().toArray();
            for (int page : pages) prepareRange(page, page + 256, 2);
        }
        out.writeInt(0x4c345031); // L4P1, prepared SLEIGH operations format version 1.
        out.writeInt(prepared.values().stream().mapToInt(ArrayList::size).sum());
        for (var entry : prepared.entrySet()) {
            for (Prepared instruction : entry.getValue()) {
                out.writeInt(entry.getKey());
                out.writeByte(instruction.bytes.length);
                out.write(instruction.bytes);
                out.writeShort(instruction.ops.length);
                for (Op op : instruction.ops) {
                    out.writeByte(op.code);
                    out.writeByte(useropCode(op.userop));
                    writeOperand(out, op.out);
                    writeOperand(out, op.first);
                    writeOperand(out, op.second);
                    writeOperand(out, op.third);
                }
            }
        }
    }

    private void prepareWrittenZ80Immediates() {
        int saved = pc;
        try {
            for (int address = executedZ80.nextSetBit(0); address >= 0; address = executedZ80.nextSetBit(address + 1)) {
                int operand = (address + 1) & 0xffff;
                int opcode = value(address, 1);
                // Firmware can write the immediate byte of LD r,n while advancing its modulation.
                if (!writtenZ80.get(operand) || (opcode & 0xc7) != 0x06) continue;
                byte original = memory[operand];
                pc = address;
                try {
                    for (int immediate = 0; immediate < 256; immediate++) {
                        memory[operand] = (byte)immediate;
                        decode(value(pc, 4));
                    }
                } finally {
                    memory[operand] = original;
                }
            }
        } finally {
            pc = saved;
        }
    }

    void prepareRange(int start, int end, int stride) {
        int saved = pc;
        try {
            for (pc = start; pc < end; pc += stride) {
                if (prepared.containsKey(pc)) continue;
                try {
                    decode(value(pc, 4));
                } catch (IllegalStateException e) {
                    // This is a linear decode of mixed code/data. An undecodable address
                    // stays absent, and the native runner reports it if ever executed.
                }
            }
        } finally {
            pc = saved;
        }
    }

    void prepareInstruction(int address) {
        int saved = pc;
        try {
            pc = address;
            decode(value(pc, 4));
        } finally {
            pc = saved;
        }
    }

    void prepareZ80Immediate(int address) {
        int opcode = value(address, 1);
        if (!littleEndian || (opcode != 0xfe && (opcode & 0xc7) != 0x06))
            throw new IllegalArgumentException("Expected Z80 CP n or LD r,n at " + Integer.toHexString(address));
        int saved = pc;
        byte original = memory[address + 1];
        pc = address;
        try {
            for (int n = 0; n < 256; ++n) {
                memory[address + 1] = (byte)n;
                decode(value(pc, 4));
            }
        } finally {
            memory[address + 1] = original;
            pc = saved;
        }
    }

    void jump(int address) {
        pc = normalize(address);
        writeBytes(registers, counterRegister, counterSize, pc);
    }

    private int normalize(int address) {
        return littleEndian ? address & 0xffff : address;
    }

    private int checkedAddress(int address, int size) {
        int normalized = normalize(address);
        if (normalized < 0 || size > memory.length || (!littleEndian && normalized > memory.length - size))
            throw unsupported(String.format("unmapped address %08x (+%d)", address, size));
        return normalized;
    }

    byte[] get(int address, int size) {
        address = checkedAddress(address, size);
        if (address + size <= memory.length) return Arrays.copyOfRange(memory, address, address + size);
        byte[] result = new byte[size];
        for (int i = 0; i < size; i++) result[i] = memory[(address + i) & 0xffff];
        return result;
    }

    void put(int address, byte[] bytes) {
        address = checkedAddress(address, bytes.length);
        if (address + bytes.length <= memory.length) {
            System.arraycopy(bytes, 0, memory, address, bytes.length);
        } else {
            for (int i = 0; i < bytes.length; i++) memory[(address + i) & 0xffff] = bytes[i];
        }
    }

    int value(int address, int size) {
        address = checkedAddress(address, size);
        if (address + size <= memory.length) return (int)readBytes(memory, address, size);
        int value = 0;
        for (int i = 0; i < size; i++) value |= Byte.toUnsignedInt(memory[(address + i) & 0xffff]) << (8 * i);
        return value;
    }

    int register(int address, int size) { return (int)readBytes(registers, address, size); }
    void setRegister(int address, int size, int value) { writeBytes(registers, address, size, value); }

    private long readBytes(byte[] bytes, int address, int size) {
        long value = 0;
        if (littleEndian) {
            for (int i = 0; i < size; i++) value |= (long)Byte.toUnsignedInt(bytes[address + i]) << (8 * i);
        } else {
            for (int i = 0; i < size; i++) value = (value << 8) | Byte.toUnsignedInt(bytes[address + i]);
        }
        return value;
    }

    private void writeBytes(byte[] bytes, int address, int size, long value) {
        if (littleEndian) {
            for (int i = 0; i < size; i++) bytes[address + i] = (byte)(value >>> (8 * i));
        } else {
            for (int i = 0; i < size; i++) bytes[address + size - 1 - i] = (byte)(value >>> (8 * i));
        }
    }

    private IllegalStateException unsupported(String detail) {
        return new IllegalStateException(String.format("Cached %s at %06x: %s", language.getProcessor(), pc, detail));
    }

    private Operand operand(Varnode varnode, Map<Long, Integer> tempOffsets) {
        if (varnode == null) return null;
        int width = varnode.getSize();
        if (width < 1 || width > MAX_OPERAND) throw unsupported("p-code width " + width);
        var space = varnode.getAddress().getAddressSpace();
        long offset = varnode.getOffset();
        if (varnode.isConstant()) return new Operand(Space.CONSTANT, offset, width);
        if (space.isRegisterSpace()) return new Operand(Space.REGISTER, offset, width);
        if (varnode.isUnique()) return new Operand(Space.UNIQUE, tempOffsets.get(offset), width);
        return new Operand(space.getSpaceID() == memorySpace ? Space.MEMORY : Space.OTHER, offset, width);
    }

    private static void collectTemporary(TreeSet<Long> addresses, Varnode varnode) {
        if (varnode == null || !varnode.isUnique()) return;
        for (int i = 0; i < varnode.getSize(); i++) addresses.add(varnode.getOffset() + i);
    }

    private Instruction decode(int signature) {
        var address = language.getDefaultSpace().getAddress(pc);
        byte[] bytes = get(pc, maxInstruction);
        var buffer = new ByteMemBufferImpl(address, bytes, !littleEndian);
        try {
            var prototype = language.parse(buffer, context, false);
            if (prototype.getLength() > maxInstruction || prototype.hasDelaySlots() ||
                    prototype.hasCrossBuildDependency() || prototype.hasNext2Dependency()) {
                throw unsupported("instruction requires additional fetch context");
            }
            PcodeOp[] pcode = new PseudoInstruction(address, prototype, buffer, context).getPcode();
            // P-code temporary offsets can be sparse. Keep byte aliases when compacting them.
            var tempBytes = new TreeSet<Long>();
            for (PcodeOp op : pcode) {
                collectTemporary(tempBytes, op.getOutput());
                for (var input : op.getInputs()) collectTemporary(tempBytes, input);
            }
            var tempOffsets = new HashMap<Long, Integer>();
            for (long offset : tempBytes) tempOffsets.put(offset, tempOffsets.size());
            if (tempOffsets.size() > unique.length) unique = new byte[tempOffsets.size()];
            Op[] operations = new Op[pcode.length];
            for (int i = 0; i < pcode.length; i++) {
                var op = pcode[i];
                if (z80PortSpace != -1 && op.getOpcode() == STORE && op.getInput(0).getOffset() == z80PortSpace) {
                    // HSP sheet 1 leaves IORQ disconnected. Keep the p-code branch offsets.
                    operations[i] = new Op(BRANCH, null, new Operand(Space.CONSTANT, 1, 1), null, null, null);
                    continue;
                }
                int count = op.getNumInputs();
                if (count > 3) throw unsupported("p-code operand count " + count);
                String name = op.getOpcode() == CALLOTHER
                    ? language.getUserDefinedOpName((int)op.getInput(0).getOffset()) : null;
                operations[i] = new Op(op.getOpcode(), operand(op.getOutput(), tempOffsets),
                    count > 0 ? operand(op.getInput(0), tempOffsets) : null,
                    count > 1 ? operand(op.getInput(1), tempOffsets) : null,
                    count > 2 ? operand(op.getInput(2), tempOffsets) : null, name);
            }
            int length = prototype.getLength();
            if (prepared != null) {
                byte[] instructionBytes = Arrays.copyOf(bytes, length);
                var variants = prepared.computeIfAbsent(pc, ignored -> new ArrayList<>());
                if (variants.stream().noneMatch(entry -> Arrays.equals(entry.bytes, instructionBytes)))
                    variants.add(new Prepared(instructionBytes, operations));
            }
            return new Instruction(signature, length, length > 4 ? Arrays.copyOfRange(bytes, 4, length) : null,
                operations);
        } catch (Exception error) {
            throw new IllegalStateException(String.format("Cached %s could not decode %06x",
                language.getProcessor(), pc), error);
        }
    }

    private long load(int address, int size) {
        if (size > Integer.BYTES) throw unsupported("wide memory read");
        bus.read(address, size);
        return Integer.toUnsignedLong(value(address, size));
    }

    private void store(int address, int size, long value) {
        if (size > Integer.BYTES) throw unsupported("wide memory write");
        address = checkedAddress(address, size);
        if (writtenZ80 != null) {
            for (int i = 0; i < size; i++) writtenZ80.set((address + i) & 0xffff);
        }
        if (address + size <= memory.length) {
            writeBytes(memory, address, size, value);
        } else {
            for (int i = 0; i < size; i++) memory[(address + i) & 0xffff] = (byte)(value >>> (8 * i));
        }
        bus.write(address, size, (int)value);
    }

    private long read(Operand operand) {
        return switch (operand.space) {
            case CONSTANT -> operand.offset & mask(operand.width);
            case REGISTER -> readBytes(registers, (int)operand.offset, operand.width);
            case UNIQUE -> readBytes(unique, (int)operand.offset, operand.width);
            case MEMORY -> load((int)operand.offset, operand.width);
            case OTHER -> throw unsupported("unmapped read space");
        };
    }

    private void write(Operand operand, long value) {
        switch (operand.space) {
            case REGISTER -> writeBytes(registers, (int)operand.offset, operand.width, value);
            case UNIQUE -> writeBytes(unique, (int)operand.offset, operand.width, value);
            case MEMORY -> store((int)operand.offset, operand.width, value);
            default -> throw unsupported("unmapped write space");
        }
    }

    private static long signed(long value, int width) {
        int shift = 64 - width * 8;
        return (value << shift) >> shift;
    }

    private static long mask(int width) { return -1L >>> (64 - width * 8); }

    private static int bit(boolean state) { return state ? 1 : 0; }

    private int memoryAddress(Op op) {
        if (op.first.offset != memorySpace) throw unsupported("unmapped LOAD or STORE");
        return normalize((int)read(op.second));
    }

    private boolean matches(Instruction instruction, int signature) {
        if (instruction == null || instruction.signature != signature) return false;
        if (instruction.extension != null) {
            for (int i = 0; i < instruction.extension.length; i++) {
                if (instruction.extension[i] != memory[pc + 4 + i]) return false;
            }
        }
        return true;
    }

    void step() {
        if (executedZ80 != null) executedZ80.set(pc);
        int signature = value(pc, 4);
        Instruction instruction = cache[pc];
        if (!matches(instruction, signature)) {
            long start = measure ? System.nanoTime() : 0;
            instruction = decode(signature);
            cache[pc] = instruction;
            if (measure) {
                decodeNanos += System.nanoTime() - start;
                decodes++;
            }
        }
        int index = 0;
        int remaining = 512;
        while (index < instruction.ops.length) {
            if (--remaining == 0) throw unsupported("p-code instruction did not retire");
            Op op = instruction.ops[index++];
            switch (op.code) {
                case LOAD -> write(op.out, load(memoryAddress(op), op.out.width));
                case STORE -> store(memoryAddress(op), op.third.width, read(op.third));
                case BRANCH, CBRANCH, CALL -> {
                    if (op.code == CBRANCH && read(op.second) == 0) continue;
                    if (op.first.space == Space.CONSTANT) {
                        index += (int)signed(op.first.offset, op.first.width) - 1;
                        if (index < 0 || index > instruction.ops.length) throw unsupported("p-code branch");
                    } else if (op.first.space == Space.MEMORY) {
                        jump((int)op.first.offset);
                        return;
                    } else {
                        throw unsupported("unmapped direct branch");
                    }
                }
                case BRANCHIND, CALLIND, RETURN -> {
                    jump((int)read(op.first));
                    return;
                }
                case CALLOTHER -> {
                    if (!bus.userop(op.userop)) throw unsupported("unknown userop " + op.userop);
                }
                default -> arithmetic(op);
            }
        }
        jump(pc + instruction.length);
    }

    private void arithmetic(Op op) {
        if (op.first == null || op.out == null) throw unsupported("p-code " + PcodeOp.getMnemonic(op.code));
        long a = read(op.first);
        long b = op.second == null ? 0 : read(op.second);
        int width = op.first.width;
        long result = switch (op.code) {
            case COPY, INT_ZEXT -> a;
            case INT_SEXT -> signed(a, width);
            case INT_ADD -> a + b;
            case INT_SUB -> a - b;
            case INT_MULT -> a * b;
            case INT_DIV -> Long.divideUnsigned(a, b);
            case INT_REM -> Long.remainderUnsigned(a, b);
            case INT_SDIV -> signed(a, width) / signed(b, width);
            case INT_SREM -> signed(a, width) % signed(b, width);
            case INT_2COMP -> -a;
            case INT_NEGATE -> ~a;
            case INT_XOR, BOOL_XOR -> a ^ b;
            case INT_AND, BOOL_AND -> a & b;
            case INT_OR, BOOL_OR -> a | b;
            case BOOL_NEGATE -> bit(a == 0);
            case INT_EQUAL -> bit(a == b);
            case INT_NOTEQUAL -> bit(a != b);
            case INT_LESS -> bit(Long.compareUnsigned(a, b) < 0);
            case INT_LESSEQUAL -> bit(Long.compareUnsigned(a, b) <= 0);
            case INT_SLESS -> bit(signed(a, width) < signed(b, width));
            case INT_SLESSEQUAL -> bit(signed(a, width) <= signed(b, width));
            case INT_CARRY -> bit(Long.compareUnsigned((a + b) & mask(width), a) < 0);
            case INT_SCARRY -> bit(signed(~(a ^ b) & (a ^ (a + b)), width) < 0);
            case INT_SBORROW -> bit(signed((a ^ b) & (a ^ (a - b)), width) < 0);
            case INT_LEFT -> Long.compareUnsigned(b, width * 8) >= 0 ? 0 : a << b;
            case INT_RIGHT -> Long.compareUnsigned(b, width * 8) >= 0 ? 0 : a >>> b;
            case INT_SRIGHT -> signed(a, width) >> (Long.compareUnsigned(b, width * 8 - 1) >= 0 ? width * 8 - 1 : b);
            case PIECE -> (a << (op.second.width * 8)) | b;
            case SUBPIECE -> a >>> (8 * b);
            case POPCOUNT -> Long.bitCount(a);
            case LZCOUNT -> Long.numberOfLeadingZeros(a) - (64 - width * 8);
            default -> throw unsupported("p-code " + PcodeOp.getMnemonic(op.code));
        };
        write(op.out, result);
    }
}
