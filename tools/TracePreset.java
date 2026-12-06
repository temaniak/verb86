// Execute the V4.10 factory preset path in the existing local Ghidra project.
// The board driver below models the DMA, reset, interrupt and kernel boundaries.
import ghidra.app.script.GhidraScript;
import ghidra.pcode.emu.PcodeEmulationCallbacks;
import ghidra.pcode.emu.PcodeEmulator;
import ghidra.pcode.emu.PcodeThread;
import ghidra.pcode.exec.PcodeArithmetic.Purpose;
import ghidra.pcode.exec.PcodeExecutorStatePiece;
import ghidra.pcode.exec.PcodeExecutorStatePiece.Reason;
import ghidra.pcode.exec.PcodeFrame;
import ghidra.pcode.exec.PcodeUseropLibrary;
import ghidra.program.model.address.Address;
import ghidra.program.model.address.AddressSpace;
import ghidra.program.model.lang.Language;
import ghidra.program.model.lang.LanguageID;
import ghidra.program.model.pcode.PcodeOp;
import ghidra.program.util.DefaultLanguageService;

import java.io.BufferedReader;
import java.io.BufferedOutputStream;
import java.io.DataOutputStream;
import java.io.InputStreamReader;
import java.io.PrintWriter;
import java.nio.ByteBuffer;
import java.nio.file.Files;
import java.nio.file.Path;
import java.security.MessageDigest;
import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Comparator;
import java.util.HexFormat;
import java.util.List;
import java.util.function.BiConsumer;
import java.util.function.Consumer;
import java.util.function.IntPredicate;
import java.util.zip.ZipFile;

public class TracePreset extends GhidraScript {
    private static final int MAILBOX = 0x1d00;
    private static final int RESTART_COMMAND = 0x1f;
    private static final int MAIN_LOOP = 0x0023;
    private static final int RETURN_SENTINEL = 0xdead0;
    private static final int[] WCS_LANES = {0x4300, 0x6300, 0x4280, 0x6280, 0x4180, 0x6180};
    private static final int WORDS = 80;
    private static final int LIVE_HOST_ADDRESS_SPACE = 0x100000;
    private static final int[] SLAVE_BUS = {0x48000, 0x4c000, 0x50000, 0x54000, 0x58000, 0x5c000};
    private static final String[] Z80_REGISTERS = {
        "AF", "BC", "DE", "HL", "AF_", "BC_", "DE_", "HL_", "IX", "IY", "SP", "I", "R"
    };
    private static final String[] M68K_CONTEXT = {
        "D0", "D1", "D2", "D3", "D4", "D5", "D6", "D7", "A0", "A1", "A2", "A3", "A4", "A5", "A6", "SP",
        "TF", "SVF", "IPL", "XF", "NF", "ZF", "VF", "CF"
    };
    private static final int STEP_LIMIT = 50_000;
    private static final int STARTUP_SETTLE_STEPS = 8192;
    // The Z80 can drain pending coefficient ramps within a single main-loop pass.
    private static final int MAIN_LOOP_STEP_LIMIT = 250_000;

    private Cpu[] slaves;
    private Cpu host;
    private PrintWriter trace;
    private PrintWriter stageBus;
    private PrintWriter resetBus;
    private PrintWriter readinessLog;
    private boolean captureFactoryHost;
    private int resetSlave;
    private Path output;
    private int ticks;
    private int idleBetweenCommands;
    private boolean boundedStartup;
    private boolean feedbackStartup;

    record BusWrite(long instruction, int pc, int address, byte[] bytes) { }

    private record FactoryPreset(String name, int bank, int program, int index, int record, int algorithm) { }

    private static class DabReadRequired extends IllegalStateException {
        DabReadRequired(int address, int pc) {
            super(String.format("DABRD %04x at Z80 PC %04x needs live DAB", address, pc));
        }
    }

    static class Cpu {
        private final Language language;
        private final boolean littleEndian;
        private final PcodeThread<byte[]> thread;
        private CachedPcodeCpu cached;
        private boolean stepping;
        private boolean runtimeReads;
        private long instructions;
        private long interruptibleAt = Long.MAX_VALUE;
        private IntPredicate watched;
        private BiConsumer<Integer, Integer> memoryRead;
        private Consumer<BusWrite> busWrite;

        Cpu(Language language, boolean littleEndian, String... registers) {
            this.language = language;
            this.littleEndian = littleEndian;
            var emulator = new PcodeEmulator(language, new PcodeEmulationCallbacks<byte[]>() {
                @Override
                public void beforeLoad(PcodeThread<byte[]> source, PcodeOp op, AddressSpace space,
                        byte[] offset, int size) {
                    if (space.equals(language.getDefaultSpace())) {
                        if (runtimeReads) requireMappedRead(decode(offset));
                        if (memoryRead != null) memoryRead.accept(decode(offset), size);
                    }
                }

                @Override
                public <A,U> void dataWritten(PcodeThread<byte[]> source,
                        PcodeExecutorStatePiece<A,U> piece, AddressSpace space, A offset,
                        int size, U data) {
                    if (stepping && busWrite != null && space.equals(language.getDefaultSpace())) {
                        int address = (int)piece.getAddressArithmetic().toLong(offset, Purpose.STORE);
                        if (watched.test(address) && data instanceof byte[] bytes) {
                            busWrite.accept(new BusWrite(instructions, pc(), address, bytes.clone()));
                        }
                    }
                }

                @Override
                public <A,U> void dataWritten(PcodeThread<byte[]> source,
                        PcodeExecutorStatePiece<A,U> piece, Address address, int size, U data) {
                    delegateDataWritten(source, piece, address, size, data);
                }

                @Override
                public boolean handleMissingUserop(PcodeThread<byte[]> thread, PcodeOp op,
                        PcodeFrame frame, String name, PcodeUseropLibrary<byte[]> library) {
                    return littleEndian && z80Userop(name);
                }
            });
            thread = emulator.newThread();
            put(0, new byte[65536]);
            for (String register : registers) setRegister(register, 0);
        }

        private boolean z80Userop(String name) {
            if (name.equals("enableMaskableInterrupts")) {
                interruptibleAt = instructions + 2; // EI inhibits one more instruction.
                return true;
            }
            if (name.equals("disableMaskableInterrupts")) {
                interruptibleAt = Long.MAX_VALUE;
                return true;
            }
            return name.equals("setInterruptMode");
        }

        void useCachedPcode(int addressSpaceSize) {
            if (cached != null) return;
            var registerSpace = language.getProgramCounter().getAddress().getAddressSpace();
            int registersSize = language.getRegisters().stream()
                .filter(register -> register.getAddress().getAddressSpace().equals(registerSpace))
                .mapToInt(register -> register.getOffset() + register.getMinimumByteSize()).max().orElseThrow();
            var regs = thread.getState().getVar(registerSpace.getAddress(0), registersSize, true, Reason.INSPECT);
            cached = new CachedPcodeCpu(thread.getLanguage(), thread.getContext(), get(0, addressSpaceSize), regs,
                pc(), new CachedPcodeCpu.Bus() {
                    public void read(int address, int size) {
                        if (runtimeReads) requireMappedRead(address);
                        if (memoryRead != null) memoryRead.accept(address, size);
                    }

                    public void write(int address, int size, int value) {
                        if (busWrite != null && watched.test(address)) {
                            busWrite.accept(new BusWrite(instructions, pc(), address, encode(value, size)));
                        }
                    }

                    public boolean userop(String name) {
                        return littleEndian && z80Userop(name);
                    }
                });
        }

        void measureDecoding() { if (cached != null) cached.measureDecoding(); }
        long decodeNanos() { return cached == null ? 0 : cached.decodeNanos(); }
        long decodes() { return cached == null ? 0 : cached.decodeCount(); }

        void prepareNative(Path output, String name, String[] registers) throws Exception {
            cached.startPreparation();
            try (var stream = new DataOutputStream(new BufferedOutputStream(
                    Files.newOutputStream(output.resolve(name + ".state"))))) {
                cached.writeStart(stream, instructions, interruptibleAt, registers);
            }
        }

        void exportNative(Path output, String name) throws Exception {
            if (cached == null || !cached.preparing()) return;
            try (var stream = new DataOutputStream(new BufferedOutputStream(
                    Files.newOutputStream(output.resolve(name + ".pcode"))))) {
                cached.writeCode(stream);
            }
        }

        private void requireMappedRead(int address) {
            if (address >= 0x2000 && address < 0x4000) {
                throw new DabReadRequired(address, pc());
            }
        }

        void prepareBeforeDab(PrintWriter log) {
            try {
                for (int step = 0; step < STARTUP_SETTLE_STEPS; step++) step();
            } catch (DabReadRequired stop) {
                log.println(stop.getMessage());
            }
            // Some original Z80 startup objects replace the IM1 vector
            // before their first DAB read. Translate the bytes they installed.
            cached.prepareInstruction(0x0038);
        }

        byte[] encode(int value, int size) {
            var bytes = new byte[size];
            for (int i = 0; i < size; i++) {
                bytes[littleEndian ? i : size - 1 - i] = (byte)(value >>> (i * 8));
            }
            return bytes;
        }

        private int decode(byte[] bytes) {
            int value = 0;
            for (int i = 0; i < bytes.length; i++) {
                int index = littleEndian ? bytes.length - 1 - i : i;
                value = (value << 8) | Byte.toUnsignedInt(bytes[index]);
            }
            return value;
        }

        int pc() { return cached == null ? (int)thread.getCounter().getOffset() : cached.pc(); }
        void jump(int address) {
            if (cached == null) thread.overrideCounter(language.getDefaultSpace().getAddress(address));
            else cached.jump(address);
        }

        void step() {
            int opcode = value(pc(), littleEndian ? 1 : 2);
            int bitOpcode = -1;
            if (littleEndian && opcode == 0xcb) {
                bitOpcode = value((pc() + 1) & 0xffff, 1);
            } else if (littleEndian && (opcode == 0xdd || opcode == 0xfd)
                       && value((pc() + 1) & 0xffff, 1) == 0xcb) {
                bitOpcode = value((pc() + 3) & 0xffff, 1);
            }
            if (cached == null) {
                stepping = true;
                try {
                    thread.stepInstruction();
                } finally {
                    stepping = false;
                }
            } else {
                cached.step();
            }
            instructions++;
            if ((bitOpcode & 0xc0) == 0x40) {
                // Ghidra 12.1.4 leaves S and P/V unchanged for Z80 BIT.
                int af = register("AF");
                int sign = (bitOpcode & 0x38) == 0x38 ? 0x80 : 0;
                setRegister("AF", (af & ~0x84) | ((af & 0x40) != 0 ? 0x04 : sign));
            } else if ((opcode & 0xf130) == 0xd100 && (opcode & 0xc0) != 0xc0) {
                // Ghidra 12.1.4 updates C but omits X in its M68k ADDX semantics.
                setRegister("XF", register("CF"));
            }
        }

        void watch(IntPredicate filter, Consumer<BusWrite> sink) {
            watched = filter;
            busWrite = sink;
        }

        Cpu copyZ80() {
            Cpu copy = z80(language);
            copy.put(0, get(0, 0x10000));
            for (String register : Z80_REGISTERS) copy.setRegister(register, register(register));
            copy.interruptibleAt = interruptibleAt == Long.MAX_VALUE ? Long.MAX_VALUE :
                Math.max(0, interruptibleAt - instructions);
            copy.jump(pc());
            return copy;
        }

        void enterIm1() {
            int sp = (register("SP") - 2) & 0xffff;
            setRegister("SP", sp);
            put(sp, pc(), 2);
            interruptibleAt = Long.MAX_VALUE;
            jump(0x0038);
        }

        void put(int address, byte[] bytes) {
            if (cached == null) {
                // Supplying a peripheral read can update the backing bytes
                // during a guest instruction. Only guest stores drive the bus.
                boolean wasStepping = stepping;
                stepping = false;
                try {
                    thread.getState().setVar(language.getDefaultSpace().getAddress(address),
                        bytes.length, true, bytes);
                } finally {
                    stepping = wasStepping;
                }
            } else {
                cached.put(address, bytes);
            }
        }

        void put(int address, int value, int size) { put(address, encode(value, size)); }

        byte[] get(int address, int size) {
            if (cached != null) return cached.get(address, size);
            return thread.getState().getVar(language.getDefaultSpace().getAddress(address),
                size, true, Reason.INSPECT);
        }

        int value(int address, int size) {
            return cached == null ? decode(get(address, size)) : cached.value(address, size);
        }

        int register(String name) {
            var register = language.getRegister(name);
            return cached == null ? decode(thread.getState().getVar(register, Reason.INSPECT))
                : cached.register(register.getOffset(), register.getMinimumByteSize());
        }

        void setRegister(String name, int value) {
            var register = language.getRegister(name);
            if (cached == null) thread.getState().setVar(register, encode(value, register.getMinimumByteSize()));
            else cached.setRegister(register.getOffset(), register.getMinimumByteSize(), value);
        }

        void stepTo(int stop) {
            stepTo(stop, STEP_LIMIT);
        }

        void stepTo(int stop, int limit) {
            for (int i = 0; pc() != stop && i < limit; i++) step();
            if (pc() != stop) throw new IllegalStateException(String.format(
                "CPU did not reach %04x, PC=%04x", stop, pc()));
        }
    }

    private static Cpu z80(Language language) {
        return new Cpu(language, true, Z80_REGISTERS);
    }

    private static void checkM68kExtend(Language language) {
        Cpu cpu = new Cpu(language, false, "D0", "D1", "D2", "D3", "XF", "ZF");
        cpu.put(0, HexFormat.of().parseHex("d380d742")); // ADDX.L D0,D1, then ADDX.W D2,D3
        cpu.setRegister("D0", -1);
        cpu.setRegister("D1", 1);
        cpu.jump(0);
        cpu.step();
        if (cpu.register("D1") != 0 || cpu.register("XF") != 1) {
            throw new IllegalStateException("ADDX.L did not propagate the carry to X");
        }
        cpu.step();
        if (cpu.register("D3") != 1 || cpu.register("XF") != 0) {
            throw new IllegalStateException("ADDX.W did not consume the previous X");
        }
    }

    private static byte[] readWcs(Cpu cpu, int page) {
        var binary = new byte[WORDS * WCS_LANES.length];
        for (int lane = 0; lane < WCS_LANES.length; lane++) {
            var bytes = cpu.get(WCS_LANES[lane] + 0x400 * page, WORDS);
            System.arraycopy(bytes, 0, binary, lane * WORDS, WORDS);
        }
        return binary;
    }

    private static String hash(byte[] bytes) throws Exception {
        return HexFormat.of().formatHex(MessageDigest.getInstance("SHA-256").digest(bytes));
    }

    private int argument(int index) {
        return host.value(host.register("SP") + 4 * (index + 1), 4);
    }

    private void returnToHost(int value) {
        int sp = host.register("SP");
        host.setRegister("D0", value);
        host.jump(host.value(sp, 4));
        host.setRegister("SP", sp + 4);
    }

    private int postHostEvent(int address, int token) {
        // TRAP #0, service 8 (0x6081e), with no separate waiting task.
        int status = token == 0 ? 6 : host.value(address, 4) == 0 ? 0 : 5;
        if (status == 0) host.put(address, token, 4);
        trace.printf("Host event post %06x value=%x status=%d%n", address, token, status);
        return status;
    }

    private void stageResetPins(int id, boolean released) {
        int pair = id / 2, shadow = 0xe450 + pair;
        int port = host.value(0xa8818 + 4 * pair, 4);
        int reset = host.value(0xa882a + id, 1);
        int data = host.value(shadow, 1) | host.value(0xa8824 + id, 1);
        data = released ? data | reset : data & ~reset;
        // Final port and RAM values of the original staged calls. The live
        // driver must still timestamp the SPxWR/ edge before applying either.
        host.put(port, data, 1);
        host.put(shadow, data, 1);
    }

    private void loadSlave() {
        int id = argument(0);
        int source = argument(1);
        int size = argument(2);
        if (source != 0x89d26 || size != 0xb00 || argument(3) != MAILBOX) {
            throw new IllegalStateException("Unexpected Z80 reset upload");
        }
        Cpu slave = slaves[id];
        slave.put(0, host.get(source, size));
        for (int address : new int[]{0x1f06, MAILBOX, 0x1f0c}) slave.put(address, 0, 1);
        stageResetPins(id, true); // 0x08928c, 0x0892a6
        slave.jump(0);
        slave.stepTo(MAIN_LOOP);
        host.put(0xe44a + id, 1, 1);
        if (readinessLog != null) {
            readinessLog.printf("loader\t%d\t%06x\t%04x\t%04x\t%06x%n", id, source, size,
                argument(3), host.value(0xe432 + 4 * id, 4));
        }
        trace.printf("HSP%d reset upload from %06x, %d bytes, reached Z80 PC=%04x%n",
            id, source, size, slave.pc());
    }

    private static void runMainLoop(Cpu slave, int passes) {
        for (int i = 0; i < passes; i++) {
            slave.step();
            slave.stepTo(MAIN_LOOP, MAIN_LOOP_STEP_LIMIT);
        }
    }

    static int z80Ticks(Cpu cpu, int pc, int opcode, int next) {
        int x = opcode >> 6, y = (opcode >> 3) & 7, z = opcode & 7;
        int following = (pc + 1) & 0xffff;
        if (opcode == 0xed) {
            int op = cpu.value(following, 1);
            if ((op & 0xc7) == 0x43) return 20; // LD (nn),rr or LD rr,(nn)
            if ((op & 0xc7) == 0x42) return 15; // ADC/SBC HL,rr
            if (op == 0x44 || op == 0x56) return 8; // NEG, IM 1
            if (op == 0x45 || op == 0x4d) return 14;
            if (op == 0xa0 || op == 0xa8) return 16;
            if (op == 0xb0 || op == 0xb8) return next == pc ? 21 : 16;
        } else if (opcode == 0xcb) {
            int op = cpu.value(following, 1);
            return (op & 7) != 6 ? 8 : op >> 6 == 1 ? 12 : 15;
        } else if (opcode == 0xdd || opcode == 0xfd) {
            int op = cpu.value(following, 1);
            if (op == 0xcb) return (cpu.value(following + 2, 1) >> 6) == 1 ? 20 : 23;
            if (op == 0xe1) return 14;
            if (op == 0xe5) return 15;
            if (op == 0xe9) return 8;
            if (op == 0x21) return 14;
            if ((op & 0xcf) == 0x09) return 15; // ADD IX/IY, register pair (Zilog UM0080).
            if (op == 0x22 || op == 0x2a) return 20;
            if (op == 0x23 || op == 0x2b) return 10;
            if (op == 0x34 || op == 0x35) return 23;
            if (op == 0x36) return 19;
            if (op >> 6 == 1 && op != 0x76 && ((op & 7) == 6 || (op & 0x38) == 0x30)) return 19;
            if (op >> 6 == 2 && (op & 7) == 6) return 19;
        } else if (x == 0) {
            return switch (z) {
                case 0 -> y < 2 ? 4 : y == 3 ? 12 : next == ((pc + 2) & 0xffff) ?
                    (y == 2 ? 8 : 7) : (y == 2 ? 13 : 12);
                case 1 -> (y & 1) == 0 ? 10 : 11;
                case 2 -> y < 4 ? 7 : y < 6 ? 16 : 13;
                case 3 -> 6;
                case 4, 5 -> y == 6 ? 11 : 4;
                case 6 -> y == 6 ? 10 : 7;
                default -> 4;
            };
        } else if (x == 1 && opcode != 0x76) {
            return y == 6 || z == 6 ? 7 : 4;
        } else if (x == 2) {
            return z == 6 ? 7 : 4;
        } else if (x == 3) {
            switch (z) {
                case 0 -> { return next == following ? 5 : 11; }
                case 1 -> { return (y & 1) == 0 || y == 1 ? 10 : y == 7 ? 6 : 4; }
                case 2 -> { return 10; }
                case 3 -> {
                    if (y == 0) return 10;
                    if (y == 2) return 11; // OUT (n), A
                    if (y == 4) return 19;
                    if (y >= 5) return 4;
                }
                case 4 -> { return next == ((pc + 3) & 0xffff) ? 10 : 17; }
                case 5 -> {
                    if ((y & 1) == 0) return 11;
                    if (y == 1) return 17;
                }
                case 6 -> { return 7; }
                case 7 -> { return 11; }
            }
        }
        throw new IllegalStateException(String.format("No Z80 timing for %02x at %04x", opcode, pc));
    }

    private static boolean isWcs(int address) {
        for (int lane : WCS_LANES) {
            int slot = (address & ~0x400) - lane;
            if (slot >= 0 && slot < WORDS) return true;
        }
        return false;
    }

    private static boolean isSlaveStrobe(int address) {
        return address >= 0x4000 && address <= 0x4003;
    }

    private record RuntimeCase(String name, String setting, int frames, int firstTick, int left, int right) {
        static List<RuntimeCase> load(Path plan) throws Exception {
            List<RuntimeCase> cases = new ArrayList<>();
            for (String line : Files.readAllLines(plan)) {
                if (line.isBlank() || line.startsWith("#")) continue;
                String[] fields = line.strip().split("\\s+");
                if (fields.length != 6 || !fields[0].matches("[a-z0-9-]+") ||
                        !List.of("stock", "edited").contains(fields[1])) {
                    throw new IllegalArgumentException("Expected name setting frames first-tick left-peak right-peak");
                }
                var test = new RuntimeCase(fields[0], fields[1], Integer.parseInt(fields[2]),
                    Integer.parseInt(fields[3]), Integer.decode(fields[4]), Integer.decode(fields[5]));
                if (test.frames <= 0 || test.firstTick <= WORDS || test.firstTick > 7665 ||
                        test.left < 0 || test.left > 255 || test.right < 0 || test.right > 255 ||
                        cases.stream().anyMatch(previous -> previous.name.equals(test.name))) {
                    throw new IllegalArgumentException("Invalid or repeated runtime case " + test.name);
                }
                cases.add(test);
            }
            if (cases.isEmpty()) throw new IllegalArgumentException("No runtime cases in " + plan);
            return cases;
        }
    }

    private record RuntimeState(Cpu[] copies, int[] peakPointers) { }

    private record ClockEvent(long tick, int slave, String kind, int pc, int address, String data) {
        String csv() { return String.format("%d,%d,%s,%04x,%04x,%s", tick, slave, kind, pc, address, data); }
    }

    private RuntimeState runtimeState() {
        Cpu[] copies = Arrays.stream(slaves).map(Cpu::copyZ80).toArray(Cpu[]::new);
        int[] pointers = new int[slaves.length];
        for (int id = 0; id < pointers.length; id++) {
            pointers[id] = host.value(0x406 + 4 * id, 4);
            trace.printf("HSP%d peak pointer %06x%n", id, pointers[id]);
            if (pointers[id] != 0 && pointers[id] != SLAVE_BUS[id] + 0x1ef0) {
                throw new IllegalStateException("Unexpected peak pointer for HSP" + id);
            }
        }
        return new RuntimeState(copies, pointers);
    }

    private static class SlaveClock {
        private final Cpu cpu;
        private final int id;
        private final Consumer<ClockEvent> events;
        private final List<BusWrite> writes = new ArrayList<>();
        private final int[] seenPeak = {-1, -1};
        private long tick;
        private boolean irqPending;
        private int irqReturn = -1;
        private long irqComplete;

        SlaveClock(Cpu cpu, int id, Consumer<ClockEvent> events) {
            this.cpu = cpu;
            this.id = id;
            this.events = events;
            cpu.runtimeReads = true;
            cpu.watch(address -> isWcs(address) || isSlaveStrobe(address) || address >= 0x8000,
                writes::add);
        }

        void advance(long stop) {
            if (!writes.isEmpty()) throw new IllegalStateException("Z80 bus write outside the clocked instruction");
            while (tick < stop) {
                if (irqPending && cpu.instructions >= cpu.interruptibleAt) {
                    int command = cpu.value(MAILBOX, 1);
                    irqReturn = cpu.pc();
                    emit(tick, "im1", irqReturn, MAILBOX, hex(command));
                    cpu.enterIm1();
                    irqPending = false;
                    tick += 13;
                    continue;
                }
                int pc = cpu.pc(), op = cpu.value(pc, 1);
                if (op == 0x3a || op == 0x2a) {
                    int source = cpu.value(pc + 1, 2);
                    cpu.requireMappedRead(source);
                    if (op == 0x3a && (source == 0x1ef0 || source == 0x1ef1)) {
                        int value = cpu.value(source, 1), channel = source - 0x1ef0;
                        if (seenPeak[channel] != value) {
                            emit(tick, "peak_read", pc, source, hex(value));
                            seenPeak[channel] = value;
                        }
                    }
                }
                boolean reti = irqReturn >= 0 && op == 0xed && cpu.value(pc + 1, 1) == 0x4d;
                // Firmware can reset SP and push a new continuation before RETI.
                int returnSp = reti ? cpu.register("SP") : 0;
                int returnPc = reti ? cpu.value(returnSp, 2) : 0;
                cpu.step();
                tick += z80Ticks(cpu, pc, op, cpu.pc());
                for (BusWrite write : writes) {
                    for (int i = 0; i < write.bytes.length; i++) {
                        int address = write.address + i;
                        long writeTick = tick - 3L * (write.bytes.length - i - 1);
                        String kind = isWcs(address) ? "wcs" : isSlaveStrobe(address) ? "strobe" : "unused";
                        emit(writeTick, kind, write.pc, address, hex(Byte.toUnsignedInt(write.bytes[i])));
                        if (address == 0x4003) tick += WORDS - tick % WORDS;
                    }
                }
                writes.clear();
                if (reti) {
                    if (cpu.pc() != returnPc || cpu.register("SP") != ((returnSp + 2) & 0xffff) ||
                            cpu.value(MAILBOX, 1) != 0) {
                        throw new IllegalStateException(String.format(
                            "HSP%d RETI did not pop %04x from %04x with mailbox cleared (PC %04x, mailbox %02x)",
                            id, returnPc, returnSp, cpu.pc(), cpu.value(MAILBOX, 1)));
                    }
                    emit(tick, "reti", pc, MAILBOX, "00");
                    irqReturn = -1;
                    irqComplete = tick;
                }
            }
        }

        boolean interruptDone(long now) {
            return !irqPending && irqReturn < 0 && now >= irqComplete;
        }

        void hostWrite(byte[] data) {
            cpu.put(0x1ef0, data);
            emit(tick, "peak_dma", 0x673a4, 0x1ef0, HexFormat.of().formatHex(data));
        }

        private void emit(long at, String kind, int pc, int address, String data) {
            events.accept(new ClockEvent(at, id, kind, pc, address, data));
        }
    }

    private static String hex(int value) {
        return HexFormat.of().toHexDigits((byte)value);
    }

    private void captureRuntime(RuntimeCase test, RuntimeState state) throws Exception {
        if (state == null) throw new IllegalArgumentException("Edited capture needs a parameter change");
        try (var bus = new PrintWriter(Files.newBufferedWriter(output.resolve(test.name + "-runtime.csv")))) {
            bus.println("zclk,slave,kind,pc,address,bytes");
            SlaveClock[] clocks = new SlaveClock[slaves.length];
            for (int id = 0; id < clocks.length; id++) {
                host.put(0x406 + 4 * id, state.peakPointers[id], 4);
                clocks[id] = new SlaveClock(state.copies[id].copyZ80(), id, event -> bus.println(event.csv()));
            }
            host.put(0x41e, 0, 4);
            host.put(0x4000d, 0, 1); // OVLDB is clear in this trace fixture.
            List<BusWrite> writes = new ArrayList<>();
            host.watch(address -> address == 0 || address == SLAVE_BUS[0] + 0x1ef0 ||
                address == SLAVE_BUS[1] + 0x1ef0, writes::add);
            try {
                long end = (long)test.frames * WORDS;
                // DUART IP2 = 500 kHz, reload $01f3, interrupt every two counts.
                // 3.84 MHz ZCLK gives 191616/25 ZCLK per interrupt at 48 kHz.
                for (long n = 0; ; n++) {
                    long tick = test.firstTick + (191616 * n + 24) / 25;
                    if (tick >= end) break;
                    for (SlaveClock clock : clocks) clock.advance(tick);
                    host.put(0xc0003, n == 0 ? test.left : 0, 1);
                    host.put(0xc0004, n == 0 ? test.right : 0, 1);
                    bus.printf("%d,-1,duart_irq,67324,40005,08%n", tick);
                    // Enter after the DUART acknowledge and kernel clock service.
                    execute(0x6732e, 0x671be);
                    for (BusWrite write : writes) {
                        if (write.pc != 0x673a4 || write.bytes.length != 4) {
                            throw new IllegalStateException("Unexpected write in the original host peak loop");
                        }
                        if (write.address == 0) {
                            bus.printf("%d,-1,host_ram,673a4,0000,%s%n", tick, HexFormat.of().formatHex(write.bytes));
                            continue;
                        }
                        int id = write.address == SLAVE_BUS[0] + 0x1ef0 ? 0 : 1;
                        clocks[id].hostWrite(write.bytes);
                    }
                    writes.clear();
                }
                for (int id = 0; id < clocks.length; id++) {
                    clocks[id].advance(end);
                    int page = clocks[id].cpu.value(0x4000, 1) & 1;
                    Files.write(output.resolve(test.name + "-hsp" + id + "-end.wcs"),
                        readWcs(clocks[id].cpu, page));
                }
            } finally {
                host.watch(null, null);
            }
        }
    }

    private record AdGate(int slot, int channel) { }
    private record Edit(int parameter, int value) { }

    private class LiveSession {
        private final PrintWriter protocol;
        private final PrintWriter bus;
        private final SlaveClock[] clocks = new SlaveClock[slaves.length];
        private final List<AdGate> gates = new ArrayList<>();
        private final List<BusWrite> peakWrites = new ArrayList<>();
        private final int[] peak = new int[2];
        private final byte[] record;
        private final ArrayDeque<Edit> edits = new ArrayDeque<>();
        private final byte[][] initial = new byte[slaves.length][];
        private final int[] active = new int[slaves.length];
        private long cursor;
        private long frames;
        private long irqNumber;
        private Edit currentEdit;
        private int waitingSlave = -1;
        private boolean measure;
        private boolean cached;
        private long z80Nanos;
        private long hostNanos;
        private Path preparedDirectory;

        LiveSession(FactoryPreset preset, PrintWriter protocol, PrintWriter bus) {
            this.protocol = protocol;
            this.bus = bus;
            record = host.get(preset.record, 16 + 2 * host.value(preset.record + 14, 2));
            host.put(0x41e, 0, 4);
            host.put(0x4000d, 0, 1);
            for (int id = 0; id < clocks.length; id++) {
                active[id] = slaves[id].value(0x4000, 1) & 1;
                initial[id] = readWcs(slaves[id], active[id]);
                clocks[id] = new SlaveClock(slaves[id], id, this::event);
                for (int slot = 0; slot < WORDS; slot++) {
                    int io = initial[id][4 * WORDS + slot] & 255;
                    int control = initial[id][5 * WORDS + slot] & 255;
                    int channel = adcChannel(io, control);
                    if (channel >= 0) gates.add(new AdGate(slot, channel));
                }
            }
            gates.sort(Comparator.comparingInt(AdGate::slot));
        }

        void useCachedCpus(String scope) {
            if (frames != 0 || currentEdit != null || cached)
                throw new IllegalStateException("Select the CPU runtime before processing");
            if (!scope.equals("z80") && !scope.equals("all"))
                throw new IllegalArgumentException("Expected cached p-code scope z80 or all");
            for (Cpu slave : slaves) slave.useCachedPcode(0x10000);
            if (scope.equals("all")) host.useCachedPcode(LIVE_HOST_ADDRESS_SPACE);
            cached = true;
        }

        void startNativePreparation() throws Exception {
            useCachedCpus("all");
            preparedDirectory = Files.createDirectory(output.resolve("native-controller"));
            host.prepareNative(preparedDirectory, "host", M68K_CONTEXT);
            for (int id = 0; id < clocks.length; id++)
                slaves[id].prepareNative(preparedDirectory, "z80-" + id, Z80_REGISTERS);
            try (var stream = new DataOutputStream(new BufferedOutputStream(
                    Files.newOutputStream(preparedDirectory.resolve("board.state"))))) {
                stream.writeInt(0x4c344231); // L4B1
                stream.writeInt(ticks);
                stream.writeInt(record.length);
                stream.write(record);
            }
            if (feedbackStartup) Files.createFile(preparedDirectory.resolve("dab-feedback"));
        }

        void finishNativePreparation() throws Exception {
            if (preparedDirectory == null) return;
            host.exportNative(preparedDirectory, "host");
            for (int id = 0; id < clocks.length; id++)
                slaves[id].exportNative(preparedDirectory, "z80-" + id);
        }

        void saveCpuState() throws Exception {
            try (var state = new PrintWriter(Files.newBufferedWriter(output.resolve("live-cpu-state.tsv")))) {
                state.print("cpu\tzclk\tinstructions\tpc\tirq_eligible_after\tirq_pending\tirq_return\tram_sha256");
                for (String register : Z80_REGISTERS) state.print("\t" + register);
                state.println();
                for (SlaveClock clock : clocks) {
                    Cpu slave = clock.cpu;
                    state.printf("%d\t%d\t%d\t%04x\t%d\t%b\t%d\t%s", clock.id, clock.tick, slave.instructions,
                        slave.pc(), slave.interruptibleAt, clock.irqPending, clock.irqReturn, hash(slave.get(0, 0x10000)));
                    for (String register : Z80_REGISTERS) state.printf("\t%04x", slave.register(register));
                    state.println();
                }
            }
            try (var state = new PrintWriter(Files.newBufferedWriter(output.resolve("live-host-state.tsv")))) {
                state.print("zclk\tinstructions\tpc\tirq_count\tram_sha256");
                for (String register : M68K_CONTEXT) state.print("\t" + register);
                state.println();
                state.printf("%d\t%d\t%06x\t%d\t%s", cursor, host.instructions, host.pc(), irqNumber,
                    hash(host.get(0, LIVE_HOST_ADDRESS_SPACE)));
                for (String register : M68K_CONTEXT) state.printf("\t%08x", host.register(register));
                state.println();
            }
        }

        private int adcChannel(int io, int control) {
            int address = io & 0x1f;
            return (io & 0x80) == 0 && (control & 0x20) == 0 && (address == 0x1c || address == 0x1d)
                ? address - 0x1c : -1;
        }

        private void event(ClockEvent event) {
            bus.println(event.csv());
            if (event.kind.equals("wcs")) {
                int id = event.slave, selected = active[id] * 0x400;
                for (int lane = 4; lane <= 5; lane++) {
                    int slot = event.address - WCS_LANES[lane] - selected;
                    if (slot < 0 || slot >= WORDS) continue;
                    int oldGate = adcChannel(initial[id][4 * WORDS + slot] & 255,
                        initial[id][5 * WORDS + slot] & 255);
                    int newGate = adcChannel(slaves[id].value(WCS_LANES[4] + selected + slot, 1),
                        slaves[id].value(WCS_LANES[5] + selected + slot, 1));
                    if (oldGate != newGate && preparedDirectory == null) {
                        throw new IllegalStateException("Live ADC gate moved in WCS");
                    }
                }
                if (protocol != null) protocol.println("L480 W " + event.csv());
            }
            if (event.kind.equals("strobe") && event.address != 0x4002 && event.address != 0x4003) {
                // Native preparation exports CPU code. The native board applies the WCS page latch.
                if (preparedDirectory != null && event.address == 0x4000) return;
                throw new IllegalStateException(String.format("Live board strobe %04x requires phase support", event.address));
            }
        }

        void addEdit(Edit edit) throws Exception {
            if (edit.parameter < 0 || 16 + 2L * edit.parameter >= record.length ||
                    edit.value < 0 || edit.value > 0xffff || edits.size() >= 16) {
                throw new IllegalArgumentException("Live edit is out of range or the control queue is full");
            }
            edits.add(edit);
            runHost();
        }

        private void runHost() throws Exception {
            if (waitingSlave >= 0 && !clocks[waitingSlave].interruptDone(cursor)) return;
            long start = measure ? System.nanoTime() : 0;
            pumpHost();
            if (measure) hostNanos += System.nanoTime() - start;
        }

        private void pumpHost() throws Exception {
            if (waitingSlave >= 0) {
                returnToHost(0); // Keep the staged driver's synchronous mailbox completion boundary.
                waitingSlave = -1;
            }
            if (currentEdit == null) {
                currentEdit = edits.poll();
                if (currentEdit == null) return;
                int offset = 16 + 2 * currentEdit.parameter;
                record[offset] = (byte)(currentEdit.value >> 8);
                record[offset + 1] = (byte)currentEdit.value;
                host.put(0x8000, record);
                event(new ClockEvent(cursor, -1, "parameter_start", 0x07a778,
                    currentEdit.parameter, HexFormat.of().toHexDigits((short)currentEdit.value)));
                beginHostCall(0x07a778, 0xb800, 0, 0x8000);
            }
            for (int step = 0; step < 500_000; step++) {
                int pc = host.pc();
                if (pc == RETURN_SENTINEL) {
                    event(new ClockEvent(cursor, -1, "parameter_done", pc,
                        currentEdit.parameter, HexFormat.of().toHexDigits((short)currentEdit.value)));
                    currentEdit = null;
                    return;
                }
                if (pc == 0x89930) {
                    waitingSlave = argument(0);
                    if (waitingSlave < 0 || waitingSlave >= clocks.length) {
                        throw new IllegalStateException("Live control reached an unavailable Z80");
                    }
                    clocks[waitingSlave].irqPending = true;
                    return;
                }
                if (pc < 0x60000 || pc >= 0xc0000 || pc == 0x9837a) {
                    throw new IllegalStateException(String.format("Live control stopped at 68008 PC=%06x", pc));
                }
                if (pc == 0x893c4) {
                    int port = host.register("A0"), data = host.register("D1") & 255;
                    event(new ClockEvent(cursor, host.register("D2") & 0xffff, "unclocked_pctl", pc, port, hex(data)));
                    if (preparedDirectory != null) {
                        Files.writeString(preparedDirectory.resolve("partial-reset-trace"),
                            "Instruction coverage ends before the first unclocked PCTL write.\n");
                        finishNativePreparation();
                    }
                    throw new IllegalStateException(String.format("68008 %06x PCTL %06x=%02x needs the host write phase", pc, port, data));
                }
                if (!hostBoundary(false)) host.step();
            }
            throw new IllegalStateException(String.format("Live control exceeded host step bound at %06x", host.pc()));
        }

        private void advance(long fence) throws Exception {
            while (cursor < fence && (currentEdit != null || !edits.isEmpty())) {
                cursor++;
                advanceSlaves(cursor);
                runHost();
            }
            advanceSlaves(fence);
            cursor = fence;
        }

        private void advanceSlaves(long fence) {
            long start = measure ? System.nanoTime() : 0;
            for (SlaveClock clock : clocks) clock.advance(fence);
            if (measure) z80Nanos += System.nanoTime() - start;
        }

        private void timer(long deadline) throws Exception {
            while (true) {
                long irq = 7665 + (191616 * irqNumber + 24) / 25;
                if (irq >= deadline) break;
                advance(irq);
                serviceTimer(irq);
            }
        }

        // Also used after exporting the checkpoint to translate the host ISR without stepping either Z80.
        private void serviceTimer(long irq) throws Exception {
            long start = measure ? System.nanoTime() : 0;
            event(new ClockEvent(irq, -1, "duart_irq", 0x67324, 0x40005, "08"));
            host.put(0xc0003, peak[0], 1);
            host.put(0xc0004, peak[1], 1);
            int pc = host.pc();
            int[] registers = Arrays.stream(M68K_CONTEXT).mapToInt(host::register).toArray();
            host.watch(address -> address == 0 || address == SLAVE_BUS[0] + 0x1ef0 ||
                address == SLAVE_BUS[1] + 0x1ef0, peakWrites::add);
            try {
                executeOnStack(0x6732e, 0x671be, 0xb600, false);
            } finally {
                host.watch(null, null);
            }
            host.jump(pc);
            for (int i = 0; i < registers.length; i++) host.setRegister(M68K_CONTEXT[i], registers[i]);
            for (BusWrite write : peakWrites) {
                if (write.pc != 0x673a4 || write.bytes.length != 4) {
                    throw new IllegalStateException("Unexpected bus write in the original host peak handler");
                }
                if (write.address == 0) {
                    event(new ClockEvent(irq, -1, "host_ram", write.pc, 0,
                        HexFormat.of().formatHex(write.bytes)));
                } else {
                    int id = write.address == SLAVE_BUS[0] + 0x1ef0 ? 0 : 1;
                    clocks[id].hostWrite(write.bytes);
                }
            }
            peakWrites.clear();
            Arrays.fill(peak, 0);
            irqNumber++;
            ticks++;
            if (measure) hostNanos += System.nanoTime() - start;
        }

        void samples(byte[] payload) throws Exception {
            if (payload.length < 8 || payload.length > 4096 || payload.length % 8 != 0) {
                throw new IllegalArgumentException("Live block requires 1..512 stereo codes");
            }
            ByteBuffer input = ByteBuffer.wrap(payload);
            while (input.hasRemaining()) {
                int left = input.getInt(), right = input.getInt();
                if ((left & ~0x3ffff) != 0 || (right & ~0x3ffff) != 0) {
                    throw new IllegalArgumentException("Live A/D code exceeds 18 bits");
                }
                for (AdGate gate : gates) {
                    long at = frames * WORDS + gate.slot;
                    timer(at + 1); // A peak read at the same tick sees the previous interval.
                    int code = gate.channel == 0 ? left : right;
                    if ((code & 0x20000) == 0) peak[gate.channel] = Math.max(peak[gate.channel], code >> 9);
                }
                long end = (frames + 1) * WORDS;
                timer(end);
                advance(end);
                frames++;
            }
        }
    }

    private void serveLive(FactoryPreset preset) throws Exception {
        BufferedReader input = new BufferedReader(new InputStreamReader(System.in));
        PrintWriter protocol = new PrintWriter(System.out, true);
        try (var bus = new PrintWriter(Files.newBufferedWriter(output.resolve("live-bus.csv")))) {
            bus.println("zclk,slave,kind,pc,address,bytes");
            var live = new LiveSession(preset, protocol, bus);
            protocol.printf("L480 READY %d %s %d %s%n", live.active[0], HexFormat.of().formatHex(live.initial[0]),
                live.active[1], HexFormat.of().formatHex(live.initial[1]));
            for (String line; (line = input.readLine()) != null;) {
                String[] fields = line.split(" ");
                long start = live.measure ? System.nanoTime() : 0;
                long hostInstructions = host.instructions;
                long hostDecodeNanos = host.decodeNanos();
                long hostDecodes = host.decodes();
                live.z80Nanos = live.hostNanos = 0;
                switch (fields[0]) {
                    case "B" -> live.samples(HexFormat.of().parseHex(fields[1]));
                    case "P" -> live.addEdit(new Edit(Integer.parseInt(fields[1]), Integer.parseInt(fields[2])));
                    case "C" -> live.useCachedCpus(fields[1]);
                    case "E" -> live.startNativePreparation();
                    case "T" -> {
                        live.measure = true;
                        host.measureDecoding();
                    }
                    case "Q" -> {
                        live.finishNativePreparation();
                        live.saveCpuState();
                        protocol.println("L480 BYE");
                        return;
                    }
                    default -> throw new IllegalArgumentException("Unknown live command");
                }
                bus.flush();
                if (start != 0) protocol.printf("L480 TIME %d %d %d %d %d %d %d%n", System.nanoTime() - start,
                    live.z80Nanos, live.hostNanos, live.currentEdit != null || !live.edits.isEmpty() ? 1 : 0,
                    host.instructions - hostInstructions, host.decodeNanos() - hostDecodeNanos,
                    host.decodes() - hostDecodes);
                protocol.printf("L480 END %d%n", live.frames);
            }
        } catch (Exception error) {
            protocol.println("L480 ERROR " + error);
            throw error;
        } finally {
            host.watch(null, null);
        }
    }

    private void dispatchMailbox(int id) throws Exception {
        Cpu slave = slaves[id];
        int command = slave.value(MAILBOX, 1);
        String arguments = switch (command) {
            case 0x01 -> "rotation=" + slave.value(MAILBOX + 1, 1);
            case 0x07 -> HexFormat.of().formatHex(slave.get(MAILBOX + 1, 4));
            case 0x08 -> HexFormat.of().formatHex(slave.get(MAILBOX + 1, 3));
            case 0x09, 0x0a, 0x0b, 0x0c -> HexFormat.of().formatHex(slave.get(MAILBOX + 2, 6));
            case 0x0f, 0x10 -> HexFormat.of().formatHex(slave.get(MAILBOX + 2, 2));
            case 0x1b, 0x1c, 0x1d, 0x1e -> HexFormat.of().formatHex(slave.get(MAILBOX + 2, 8));
            case 0x28 -> HexFormat.of().formatHex(slave.get(MAILBOX + 1, 9));
            case 0x29, 0x2a -> HexFormat.of().formatHex(slave.get(MAILBOX + 1, 4));
            case 0x36 -> HexFormat.of().formatHex(slave.get(MAILBOX + 2, 12));
            case 0x37 -> HexFormat.of().formatHex(slave.get(MAILBOX + 1, 5));
            case 0x38 -> HexFormat.of().formatHex(slave.get(MAILBOX + 1, 6));
            case 0x04, 0x1a, 0x1f -> "";
            default -> {
                if (command < 1 || command > 0x3c) {
                    throw new IllegalStateException(String.format("Mailbox %02x is outside the native IM1 table", command));
                }
                yield "";
            }
        };
        if (boundedStartup) {
            int steps = 0;
            while (slave.instructions < slave.interruptibleAt && steps++ < STEP_LIMIT) slave.step();
            if (slave.instructions < slave.interruptibleAt) {
                throw new IllegalStateException(String.format("Z80 IRQ masked at %04x", slave.pc()));
            }
        } else if (slave.pc() != MAIN_LOOP) {
            throw new IllegalStateException("Z80 was outside dispatch boundary");
        }
        int resumePc = command == RESTART_COMMAND ? MAIN_LOOP : slave.pc();
        trace.printf("HSP%d command %02x%s%n", id, command,
            arguments.isEmpty() ? "" : " " + arguments);
        if (stageBus != null) stageBus.printf("%d,%d,im1_injected,0038,1d00,%02x%n",
            slave.instructions, id, command);

        boolean capture = readinessLog != null &&
            (command == 4 || command == 1 && id == 0 || command == 0x1f && id == 1);
        if (capture) {
            // Observe a copy. Capturing decoded code never advances the factory CPU.
            String stem = String.format("hsp%d-command%02x", id, command);
            Cpu copy = slave.copyZ80();
            copy.useCachedPcode(0x10000);
            copy.prepareNative(output, stem, Z80_REGISTERS);
            copy.exportNative(output, stem);
            logReadiness("send", id, command, slave);
        }
        slave.enterIm1();
        for (int i = 0; i < STEP_LIMIT; i++) {
            int pc = slave.pc();
            if (pc == resumePc && slave.value(MAILBOX, 1) == 0) {
                if (capture) logReadiness("return", id, command, slave);
                if (command == 1) {
                    trace.printf("HSP%d staging page %s%n", id, hash(readWcs(slave, 1)));
                }
                if (!boundedStartup) runMainLoop(slave, idleBetweenCommands);
                return;
            }
            slave.step();
            if (pc == 0x0255 || pc == 0x02c0 || pc == 0x076d) {
                trace.printf("HSP%d PGSEL <- %d%n", id, slave.value(0x4000, 1) & 1);
            }
        }
        throw new IllegalStateException(String.format(
            "HSP%d command %02x timed out at PC=%04x", id, command, slave.pc()));
    }

    private void logReadiness(String event, int id, int command, Cpu slave) throws Exception {
        readinessLog.printf("%s\t%d\t%02x\t%d\t%06x\t%d\t%02x\t%04x\t%s%n",
            event, id, command, host.value(0xe44a + id, 1), host.value(0xe432 + 4 * id, 4),
            host.value(0xe454 + 4 * id, 4), slave.value(MAILBOX, 1), slave.pc(),
            hash(slave.get(0, 0x10000)));
    }

    private boolean hostBoundary(boolean staged) throws Exception {
        int entry = host.pc();
        if (entry == 0x89316 || entry == 0x893e0 || entry == 0x89534) {
            if (!staged) return false;
            if (resetBus != null) {
                resetSlave = argument(0);
                return false; // Trace the original reset driver and aperture transactions in order.
            }
        }
        switch (host.pc()) {
            case 0x89bde, 0x89be4 -> {
                if (staged) {
                    // Supply the WCO low/high transitions at the staged firmware's polling instructions.
                    int port = host.value(0x4400d, 1) & ~4;
                    host.put(0x4400d, port | (host.pc() == 0x89be4 ? 4 : 0), 1);
                }
                return false;
            }
            case 0x98608, 0x98614 -> { } // Kernel critical sections in this single-task fixture.
            case 0x984b4 -> host.put(argument(1), 0, 4); // Acquire an available semaphore.
            case 0x9847e -> {
                int status = postHostEvent(argument(0), argument(1));
                host.put(argument(2), status, 4);
                returnToHost(status);
                return true;
            }
            case 0x98498 -> {
                // Consume an existing token. Preserve the staged fixture's available wait boundary.
                int address = argument(0), token = host.value(address, 4);
                if (token != 0) host.put(address, 0, 4);
                host.put(argument(2), 0, 4);
                returnToHost(token);
                return true;
            }
            case 0x98440 -> { returnToHost(ticks); return true; }
            case 0x9845e -> ticks += argument(0);
            case 0x89154 -> {
                if (!staged) throw new IllegalStateException("Z80 reset upload needs clocked PCTL and DMA");
                loadSlave();
            }
            case 0x89316 -> {
                // Assert slave reset before loading its additional Z80 objects.
                int id = argument(0);
                stageResetPins(id, false); // 0x0893ae, 0x0893c4
                host.put(0xe454 + 4 * id, 0, 4);
                host.put(0xe44a + id, 4, 1);
            }
            case 0x893e0 -> {
                int id = argument(0), source = argument(1), size = argument(2), target = argument(3);
                if (host.value(0xe44a + id, 1) != 4 || ((size | target) & 1) != 0 ||
                        target < 0 || size <= 0 || target + size > 0x2000) {
                    throw new IllegalStateException("Invalid Z80 object DMA while reset is asserted");
                }
                slaves[id].put(target, host.get(source, size));
                trace.printf("HSP%d object DMA %06x -> %04x, %d bytes%n", id, source, target, size);
            }
            case 0x89534 -> {
                int id = argument(0);
                if (host.value(0xe44a + id, 1) != 4) {
                    throw new IllegalStateException("Z80 object reset release without reset");
                }
                stageResetPins(id, true); // 0x0895bc, 0x0895ca
                slaves[id].jump(0);
                slaves[id].stepTo(MAIN_LOOP);
                host.put(0xe44a + id, 1, 1);
                postHostEvent(0xe454 + 4 * id, 1);
            }
            case 0x89754, 0x897a2, 0x897f0 -> {
                int pc = host.pc();
                int size = pc == 0x89754 ? 1 : pc == 0x897a2 ? 2 : 4;
                slaves[argument(0)].put(argument(1), host.encode(argument(2), size));
            }
            case 0x8983e -> {
                int id = argument(0), target = argument(1), source = argument(2), size = argument(3);
                trace.printf("HSP%d DMA %06x -> %04x, %d bytes%n", id, source, target, size);
                slaves[id].put(target, host.get(source, size));
            }
            case 0x89930 -> dispatchMailbox(argument(0));
            default -> { return false; }
        }
        returnToHost(0);
        return true;
    }

    private void execute(int entry, int stop, int... arguments) throws Exception {
        executeOnStack(entry, stop, 0xb800, true, arguments);
    }

    private void beginHostCall(int entry, int sp, int... arguments) {
        host.setRegister("SP", sp);
        host.put(sp, RETURN_SENTINEL, 4);
        for (int i = 0; i < arguments.length; i++) host.put(sp + 4 * (i + 1), arguments[i], 4);
        host.jump(entry);
    }

    private void executeOnStack(int entry, int stop, int stack, boolean staged, int... arguments) throws Exception {
        beginHostCall(entry, stack, arguments);
        for (int i = 0; i < 500_000; i++) {
            int pc = host.pc();
            if (pc == stop) {
                trace.printf("68008 %06x -> %06x, %d steps%n", entry, stop, i);
                return;
            }
            if (pc < 0x60000 || pc >= 0xc0000 || pc == 0x9837a) {
                throw new IllegalStateException(String.format("Unexpected host PC=%06x", pc));
            }
            try {
                if (!hostBoundary(staged)) host.step();
            } catch (Exception e) {
                throw new Exception(String.format("68008 PC=%06x, entry=%06x", pc, entry), e);
            }
        }
        throw new IllegalStateException(String.format("Host did not finish, PC=%06x", host.pc()));
    }

    private void initializeFirmware() throws Exception {
        execute(0x066e38, RETURN_SENTINEL); // Reset calls this at 066f40. Vector 64 points to the kernel configuration.
        execute(0x06ace2, RETURN_SENTINEL); // Register the original algorithm descriptors.
        execute(0x079ff8, 0x07a066); // Discover the configured slaves and run their standby loads.
        execute(0x07d9f8, RETURN_SENTINEL, 0, 0); // Default routing and slot rotations.
    }

    private FactoryPreset factoryPreset(String name) {
        String[] parts = name.split("\\.");
        if (parts.length != 2) throw new IllegalArgumentException("Expected factory bank.program");
        int bank = Integer.parseInt(parts[0]), program = Integer.parseInt(parts[1]);
        if (bank < 1 || bank > 21 || program < 0 || program > 9) {
            throw new IllegalArgumentException("Factory slot outside the V4.10 bank table");
        }
        int ordinal = program == 0 ? 10 : program;
        int index = host.value(0x2101e + (bank - 1) * 0x18 + (ordinal - 1) * 2, 2);
        if (index == 0xffff) throw new IllegalArgumentException("Empty factory slot " + name);
        int record = host.value(0x20000 + index * 4, 4);
        return new FactoryPreset(name, bank, program, index, record, host.value(record, 2));
    }

    private void loadFactoryPreset(FactoryPreset preset) throws Exception {
        execute(0x07a74c, RETURN_SENTINEL, 0, 0, preset.index);
        int id = host.value(0xbe70, 2);
        int status = host.value(0xbe6e, 2);
        int participants = host.value(0xbb9c, 1);
        if (id != preset.algorithm || status != 4 || participants < 1 || participants > slaves.length) {
            throw new IllegalStateException(String.format(
                "Host preset selection failed, ID=%d status=%d slaves=%d", id, status, participants));
        }
        trace.printf("Factory %d.%d index=%d, algorithm=%d, status=%d, slaves=%d, mode=%d%n",
            preset.bank, preset.program, preset.index, id, status, participants, host.value(0xc1fc, 2));
        trace.print("Factory parameter words:");
        int parameterCount = host.value(preset.record + 14, 2);
        for (int parameter = 0; parameter < parameterCount; parameter++) {
            trace.printf(" %04x", host.value(0xbba2 + 2 * parameter, 2));
        }
        trace.println();
    }

    private void savePages(String suffix, boolean expectSteady) throws Exception {
        for (int id = 0; id < slaves.length; id++) {
            Cpu slave = slaves[id];
            int page = slave.value(0x4000, 1) & 1;
            byte[] wcs = readWcs(slave, page);
            runMainLoop(slave, 10);
            if (page != (slave.value(0x4000, 1) & 1)) {
                throw new IllegalStateException("Active WCS page switched during post-load capture");
            }
            byte[] later = readWcs(slave, page);
            if (!Arrays.equals(wcs, later)) {
                if (expectSteady) {
                    throw new IllegalStateException("Active WCS changed during post-load settling");
                }
                Files.write(output.resolve("hsp" + id + suffix + "-later.wcs"), later);
                for (int i = 0; i < wcs.length; i++) {
                    if (wcs[i] != later[i]) {
                        trace.printf("HSP%d%s after 10 Z80 passes lane %d slot %d: %02x -> %02x%n",
                            id, suffix, i / WORDS, i % WORDS, wcs[i], later[i]);
                    }
                }
            }
            Files.write(output.resolve("hsp" + id + suffix + ".wcs"), wcs);
            trace.printf("HSP%d%s active page %d, SHA-256 %s%n", id, suffix, page + 1, hash(wcs));
            if (!expectSteady) {
                runMainLoop(slave, 118);
                if (page != (slave.value(0x4000, 1) & 1)) {
                    throw new IllegalStateException("Active WCS page switched during settled capture");
                }
                byte[] settled = readWcs(slave, page);
                Files.write(output.resolve("hsp" + id + suffix + "-settled.wcs"), settled);
                trace.printf("HSP%d%s after 128 Z80 passes SHA-256 %s, same as pass 10=%b%n",
                    id, suffix, hash(settled), Arrays.equals(later, settled));
            }
        }
    }

    private void changeParameter(int factoryRecord, int parameter, String name, int delta) throws Exception {
        // Same algorithm ID and status 4 take the host's live parameter update branch.
        // The modified record is a RAM input to 0x07a778. Firmware and WCS stay untouched.
        int copyAddress = 0x8000;
        int parameterOffset = 16 + parameter * 2;
        int size = 16 + host.value(factoryRecord + 14, 2) * 2;
        int oldDelay = host.value(factoryRecord + parameterOffset, 2);
        trace.printf("Live %s: %04x -> %04x%n", name, oldDelay, oldDelay + delta);
        host.put(copyAddress, host.get(factoryRecord, size));
        host.put(copyAddress + parameterOffset, oldDelay + delta, 2);
        execute(0x07a778, RETURN_SENTINEL, 0, copyAddress);
    }

    private void createBoard(Language z80, byte[] image, boolean busAddresses, int cores) {
        ticks = 0;
        host = new Cpu(currentProgram.getLanguage(), false,
            "D0", "D1", "D2", "D3", "D4", "D5", "D6", "D7",
            "A0", "A1", "A2", "A3", "A4", "A5", "A6", "SP");
        host.put(0x20000, image);
        slaves = new Cpu[cores];
        for (int id = 0; id < slaves.length; id++) {
            final int slaveId = id;
            slaves[id] = z80(z80);
            if (stageBus != null) {
                slaves[id].watch(address -> isWcs(address) || isSlaveStrobe(address) || address == MAILBOX,
                    write -> stageBus.printf("%d,%d,write,%04x,%04x,%s%n", write.instruction,
                        slaveId, write.pc, write.address, HexFormat.of().formatHex(write.bytes)));
            }
            host.put(0xe41a + id * 4, busAddresses ? SLAVE_BUS[id] : 1, 4);
        }
        host.put(0xc1fe, 1, 2); // Default written by the host's version-mismatch initializer.
    }

    private void readAperture(int address, int size) {
        for (int id = 0; id < slaves.length; id++) {
            int offset = address - SLAVE_BUS[id];
            if (offset >= 0 && offset + size <= 0x2000) {
                Cpu slave = slaves[id];
                slave.step();
                host.put(address, slave.get(offset, size));
                return;
            }
        }
    }

    private boolean bindDirectSlaveRam(FactoryPreset preset) {
        boolean eq = preset.algorithm == 0x32 || preset.algorithm == 0x70;
        boolean primeTime = preset.algorithm == 0x25;
        boolean dynamics = preset.algorithm == 0x6a || preset.algorithm == 0x6b;
        if (!eq && !primeTime && !dynamics && preset.algorithm != 0x12) return false;
        for (int id = 0; id < slaves.length; id++)
            host.put(0xe41a + id * 4, SLAVE_BUS[id], 4);
        host.memoryRead = this::readAperture;
        host.watch(address -> {
            int relative = address - SLAVE_BUS[0];
            return relative >= 0 && relative < slaves.length * 0x4000 && (relative & 0x3fff) < 0x2000;
        }, write -> {
            if (primeTime && (write.pc < 0x92904 || write.pc >= 0x92d32)) return;
            if (!primeTime && !eq && !dynamics && (write.pc < 0x6cfc0 || write.pc >= 0x6d376)) return;
            int id = (write.address - SLAVE_BUS[0]) / 0x4000;
            int offset = write.address - SLAVE_BUS[id];
            if (offset + write.bytes.length > 0x2000)
                throw new IllegalStateException("DMA crosses slave RAM boundary");
            slaves[id].put(offset, write.bytes);
            String family = primeTime ? "PrimeTime" : eq ? "EQ" : dynamics ? "Dynamics" : "Pitch";
            trace.printf("68008 %06x %s DMA %06x -> S%d/%04x <- %s%n",
                write.pc, family, write.address, id, offset, HexFormat.of().formatHex(write.bytes));
        });
        return true;
    }

    // The host and the reset Z80 have independent coordinates in this staged
    // observation. No host instruction count is converted to an audio tick.
    private void traceResetWrite(BusWrite write) {
        int pc = write.pc, address = write.address;
        if (pc != 0x893c4 && pc != 0x8949e && pc != 0x894a6 && pc != 0x894c2 &&
            pc != 0x894d6 && pc != 0x894ea && pc != 0x894fc && pc != 0x8950e &&
            pc != 0x89516 && pc != 0x895bc) return;
        boolean dma = pc == 0x894c2 || pc == 0x894fc;
        resetBus.printf("host,%d,%d,,%06x,%06x,%s,%d%n", resetSlave, write.instruction, pc, address,
            dma ? "" : HexFormat.of().formatHex(write.bytes), write.bytes.length);
        if (dma) {
            int offset = address - SLAVE_BUS[resetSlave];
            if (offset < 0 || offset + write.bytes.length > 0x2000)
                throw new IllegalStateException("Z80 object transfer outside slave RAM");
            slaves[resetSlave].put(offset, write.bytes);
        }
        if (pc == 0x895bc) traceResetBoot();
    }

    private void traceResetBoot() {
        Cpu cpu = slaves[resetSlave];
        List<BusWrite> writes = new ArrayList<>();
        var oldFilter = cpu.watched;
        var oldSink = cpu.busWrite;
        cpu.watch(TracePreset::isSlaveStrobe, writes::add);
        try {
            cpu.jump(0);
            cpu.setRegister("I", 0);
            cpu.setRegister("R", 0);
            cpu.interruptibleAt = Long.MAX_VALUE;
            long elapsed = 0;
            for (int step = 0; step < STEP_LIMIT && cpu.pc() != MAIN_LOOP; step++) {
                int pc = cpu.pc(), op = cpu.value(pc, 1);
                cpu.step();
                elapsed += z80Ticks(cpu, pc, op, cpu.pc());
                for (BusWrite write : writes) {
                    if (write.bytes.length != 1 || write.pc != pc)
                        throw new IllegalStateException("Unexpected reset bus transaction");
                    resetBus.printf("z80,%d,%d,%d,%04x,%04x,%s,1%n", resetSlave, step + 1,
                        elapsed, pc, write.address, HexFormat.of().formatHex(write.bytes));
                }
                writes.clear();
            }
            if (cpu.pc() != MAIN_LOOP) throw new IllegalStateException("Z80 reset did not reach main loop");
            resetBus.printf("main,%d,,%d,%04x,,,%n", resetSlave, elapsed, cpu.pc());
        } finally {
            cpu.watch(oldFilter, oldSink);
        }
    }

    private void batch(Path plan, Language z80, byte[] image) throws Exception {
        boundedStartup = true;
        try (var results = new PrintWriter(Files.newBufferedWriter(output.resolve("native.tsv")))) {
            results.println("program\talgorithm\tload\tparam\tresult\tdetail");
            for (String line : Files.readAllLines(plan)) {
                if (line.isBlank() || line.startsWith("#")) continue;
                String[] fields = line.strip().split("\\s+");
                if ((fields.length != 4 && fields.length != 5) || !fields[0].matches("[0-9]{1,2}\\.[0-9]")) {
                    throw new IllegalArgumentException("Expected slot algorithm-ID param-index value [cores]");
                }
                int cores = fields.length == 5 ? Integer.parseInt(fields[4]) : 2;
                if (cores != 2 && cores != 4) throw new IllegalArgumentException("Batch fixture needs two or four cores");
                Path directory = output.resolve(fields[0]);
                Files.createDirectory(directory);
                String load = "blocked", param = "unavailable", result = "", detail = "";
                try (var log = new PrintWriter(Files.newBufferedWriter(directory.resolve("preset.log")))) {
                    trace = log;
                    createBoard(z80, image, true, cores);
                    host.memoryRead = this::readAperture;
                    FactoryPreset preset = factoryPreset(fields[0]);
                    if (preset.algorithm != Integer.parseInt(fields[1])) {
                        throw new IllegalStateException("Factory slot and catalog algorithm disagree");
                    }
                    bindDirectSlaveRam(preset);
                    initializeFirmware();
                    loadFactoryPreset(preset);
                    byte[][] stock = new byte[slaves.length][];
                    for (int id = 0; id < slaves.length; id++) {
                        stock[id] = startupPage(slaves[id]);
                        Files.write(directory.resolve("hsp" + id + "-stock.wcs"), stock[id]);
                    }
                    load = "active-wcs";
                    result = String.valueOf(host.value(0xbb9c, 1));
                    int index = Integer.parseInt(fields[2]), value = Integer.parseInt(fields[3]);
                    if (index >= 0) {
                        param = "blocked";
                        int delta = value - host.value(preset.record + 16 + 2 * index, 2);
                        if (fields[0].equals("1.1") && index == 0) {
                            try (var edges = new PrintWriter(Files.newBufferedWriter(directory.resolve("reset-bus.csv")))) {
                                resetBus = edges;
                                edges.println("domain,slave,instruction,local_z80_t,pc,address,bytes,width");
                                host.watch(address -> (address >= 0x4000e && address <= 0x4000f) ||
                                    address == 0xc0015 || (address >= SLAVE_BUS[0] && address < SLAVE_BUS[1] + 0x2000),
                                    this::traceResetWrite);
                                changeParameter(preset.record, index, "Hall Size", delta);
                            } finally {
                                host.watch(null, null);
                                resetBus = null;
                            }
                        } else {
                            changeParameter(preset.record, index, "catalog probe " + index, delta);
                        }
                        boolean changed = false;
                        for (int id = 0; id < slaves.length; id++) {
                            byte[] page = startupPage(slaves[id]);
                            changed |= !Arrays.equals(stock[id], page);
                            Files.write(directory.resolve("hsp" + id + "-edited.wcs"), page);
                        }
                        param = changed ? "wcs-changed" : "wcs-equal";
                    }
                } catch (Exception error) {
                    StringBuilder chain = new StringBuilder(error.toString());
                    for (Throwable cause = error.getCause(); cause != null; cause = cause.getCause()) {
                        chain.append(" | ").append(cause);
                    }
                    detail = chain.toString();
                }
                results.printf("%s\t%s\t%s\t%s\t%s\t%s%n", fields[0], fields[1], load, param, result,
                    detail.replace('\t', ' ').replace('\n', ' '));
                results.flush();
            }
        }
    }

    private FactoryPreset loadLivePreset(Language z80, byte[] image, String slot, boolean cacheSettling) throws Exception {
        createBoard(z80, image, true, 2);
        if (captureFactoryHost) {
            host.useCachedPcode(LIVE_HOST_ADDRESS_SPACE);
            host.cached.startPreparation();
        }
        host.memoryRead = this::readAperture;
        FactoryPreset selected = factoryPreset(slot);
        if (!bindDirectSlaveRam(selected) && feedbackStartup) {
            host.watch(address -> address >= 0xc0010 && address <= 0xc0012,
                write -> trace.printf("68008 %06x XREG %06x <- %s%n", write.pc, write.address,
                    HexFormat.of().formatHex(write.bytes)));
        }
        initializeFirmware();
        if (boundedStartup) {
            trace.println("Bounded startup uses native IM1 and checks for unsupported DAB reads");
            for (Cpu slave : slaves) slave.runtimeReads = true;
        }
        loadFactoryPreset(selected);
        if (cacheSettling) {
            for (Cpu slave : slaves) slave.useCachedPcode(0x10000);
        }
        if (boundedStartup) {
            for (int id = 0; id < slaves.length; id++) {
                var slave = slaves[id];
                Files.write(output.resolve("hsp" + id + "-start.wcs"), feedbackStartup
                    ? readWcs(slave, slave.value(0x4000, 1) & 1) : startupPage(slave));
            }
        } else {
            savePages("", slot.equals("6.2"));
        }
        host.memoryRead = null;
        if (feedbackStartup) host.watch(null, null);
        return selected;
    }

    private static String exceptionChain(Exception error) {
        StringBuilder chain = new StringBuilder(error.toString());
        for (Throwable cause = error.getCause(); cause != null; cause = cause.getCause()) {
            chain.append(" | ").append(cause);
        }
        return chain.toString().replace('\t', ' ').replace('\n', ' ');
    }

    private void prepareLiveBatch(Path plan, Language z80, byte[] image) throws Exception {
        Path root = output;
        try (var results = new PrintWriter(Files.newBufferedWriter(root.resolve("prepared.tsv")))) {
            results.println("slot\tstartup\tprepared\texercise\tdetail");
            for (String line : Files.readAllLines(plan)) {
                if (line.isBlank() || line.startsWith("#")) continue;
                String[] fields = line.strip().split("\\s+");
                if (fields.length != 5 || !fields[0].matches("[0-9]{1,2}\\.[0-9]")) {
                    throw new IllegalArgumentException("Expected slot parameter value frames startup");
                }
                String slot = fields[0];
                int parameter = Integer.parseInt(fields[1]), value = Integer.parseInt(fields[2]);
                int frames = Integer.parseInt(fields[3]);
                feedbackStartup = fields[4].equals("dab-feedback");
                boundedStartup = switch (fields[4]) {
                    case "main-loop" -> false;
                    case "bounded", "dab-feedback" -> true;
                    default -> throw new IllegalArgumentException("Unknown live startup mode");
                };
                int editFrame = 2048;
                if (frames <= editFrame) throw new IllegalArgumentException("Exercise ends before the edit");
                output = Files.createDirectory(root.resolve(slot));
                String prepared = "", status = "blocked", detail = "";
                try (var log = new PrintWriter(Files.newBufferedWriter(output.resolve("preset.log")));
                     var bus = new PrintWriter(Files.newBufferedWriter(output.resolve("live-bus.csv")))) {
                    trace = log;
                    bus.println("zclk,slave,kind,pc,address,bytes");
                    var selected = loadLivePreset(z80, image, slot, true);
                    var live = new LiveSession(selected, null, bus);
                    live.startNativePreparation();
                    try {
                        if (feedbackStartup) {
                            // CPU code coverage only. The exported state predates these calls. Any
                            // DAB read still fails here, and belongs to the native board execution.
                            live.serviceTimer(0);
                            for (Cpu slave : slaves) slave.prepareBeforeDab(trace);
                            if (parameter >= 0) {
                                changeParameter(selected.record, parameter, "translation probe",
                                    value - host.value(selected.record + 16 + 2 * parameter, 2));
                            }
                            status = "translation-only";
                        } else {
                            for (int frame = 0; frame < frames; frame += 256) {
                                if (frame == editFrame && parameter >= 0) live.addEdit(new Edit(parameter, value));
                                ByteBuffer block = ByteBuffer.allocate(8 * Math.min(256, frames - frame));
                                for (int at = frame; block.hasRemaining(); at++) {
                                    boolean impulse = at % 5003 == 0;
                                    block.putInt(impulse ? 0x9000 : 0).putInt(impulse ? 0x5000 : 0);
                                }
                                live.samples(block.array());
                            }
                            status = "passed";
                        }
                    } catch (Exception error) {
                        status = "partial";
                        detail = exceptionChain(error);
                    }
                    live.finishNativePreparation();
                    prepared = live.preparedDirectory.toString();
                } catch (Exception error) {
                    status = "blocked";
                    detail = exceptionChain(error);
                }
                results.printf("%s\t%s\t%s\t%s\t%s%n", slot, fields[4], prepared, status, detail);
                results.flush();
            }
        } finally {
            output = root;
        }
    }

    private void checkDiagnostics(Path archive, Language z80) throws Exception {
        byte[] diag;
        try (var zip = new ZipFile(archive.toFile());
             var entry = zip.getInputStream(zip.getEntry("480L_DIAG_27256"))) {
            diag = entry.readAllBytes();
        }
        for (int address : new int[]{0x165b0, 0x167ba, 0x169c4, 0x16bce,
                                    0x16dd8, 0x16fe2, 0x171ec}) {
            int offset = address - 0x10000;
            Cpu cpu = z80(z80);
            cpu.put(0, Arrays.copyOfRange(diag, 0x3b5e, 0x3d5e));
            cpu.put(0x1100, Arrays.copyOfRange(diag, offset, offset + 0x200));
            cpu.jump(0);
            cpu.stepTo(0x00a6);
            byte[] wcs = readWcs(cpu, 0);
            if (cpu.value(0x4000, 1) != 0 ||
                    !Arrays.equals(wcs, Arrays.copyOfRange(diag, offset, offset + wcs.length))) {
                throw new IllegalStateException(String.format("Diagnostic WCS mismatch at %06x", address));
            }
            trace.printf("Diagnostic cartridge %06x -> 480 verified WCS bytes (%s)%n", address, hash(wcs));
        }
    }

    @Override
    public void run() throws Exception {
        String[] args = getScriptArgs();
        if (args.length < 3 || args.length > 6) {
            throw new IllegalArgumentException("Expected checkout, output, idle passes, delta, preset and runtime plan");
        }
        Path checkout = Path.of(args[0]);
        output = Path.of(args[1]);
        idleBetweenCommands = Integer.parseInt(args[2]);
        if (idleBetweenCommands < 0 || idleBetweenCommands > 100) {
            throw new IllegalArgumentException("Idle passes must be between 0 and 100");
        }
        int delayDelta = args.length >= 4 ? Integer.parseInt(args[3]) : 0;
        String preset = args.length >= 5 ? args[4] : "6.2";
        String mode = args.length == 6 ? args[5] : "";
        boundedStartup = mode.equals("@live-bounded");
        boolean live = mode.equals("@live") || boundedStartup;
        boolean batch = mode.startsWith("@batch=");
        boolean prepareLive = mode.startsWith("@prepare-live=");
        boolean readiness = mode.equals("@hall-ready");
        captureFactoryHost = mode.equals("@hall-clock-code");
        List<RuntimeCase> cases = mode.isEmpty() || live || batch || prepareLive || readiness || captureFactoryHost ? List.of() : RuntimeCase.load(Path.of(mode));
        if (preset.equals("6.2") && (delayDelta < -0x139 || delayDelta > 0x2c6)) {
            throw new IllegalArgumentException("Edited Delay 1 L value is outside the 10-bit trial range");
        }
        if (preset.equals("1.1") && (delayDelta < -12 || delayDelta > 243)) {
            throw new IllegalArgumentException("Edited pre-delay is outside the 8-bit parameter field");
        }
        Path roms = checkout.resolve("roms");
        var z80 = DefaultLanguageService.getLanguageService()
            .getLanguage(new LanguageID("z80:LE:16:default"));
        byte[] image = Files.readAllBytes(roms.resolve("host-68008-v410.bin"));
        if (captureFactoryHost) {
            try (var log = new PrintWriter(Files.newBufferedWriter(output.resolve("factory-code.log")))) {
                trace = log;
                loadLivePreset(z80, image, preset, false);
                host.exportNative(output, "factory-host");
            }
            println("Large Hall factory host code captured");
            return;
        }
        if (readiness) {
            try (var log = new PrintWriter(Files.newBufferedWriter(output.resolve("preset.log")));
                 var events = new PrintWriter(Files.newBufferedWriter(output.resolve("factory.tsv")))) {
                trace = log;
                readinessLog = events;
                loadLivePreset(z80, image, preset, false);
            }
            println("Hall factory readiness capture complete");
            return;
        }
        if (batch) {
            checkM68kExtend(currentProgram.getLanguage());
            batch(Path.of(mode.substring(7)), z80, image);
            println("Lexicon 480L preset and diagnostic WCS checks passed");
            return;
        }
        if (prepareLive) {
            checkM68kExtend(currentProgram.getLanguage());
            prepareLiveBatch(Path.of(mode.substring("@prepare-live=".length())), z80, image);
            println("Lexicon 480L live factory preparation finished");
            return;
        }
        if (!cases.isEmpty()) Files.copy(Path.of(args[5]), output.resolve("runtime-plan.txt"));
        try (var writer = new PrintWriter(Files.newBufferedWriter(output.resolve("preset.log")));
             var staged = cases.isEmpty() ? null : new PrintWriter(Files.newBufferedWriter(
                 output.resolve("loader-bus.csv")))) {
            trace = writer;
            stageBus = staged;
            if (staged != null) staged.println("instruction,slave,kind,pc,address,bytes");
            trace.println("V4.10 host and HSP initialization from staged board state");
            checkM68kExtend(currentProgram.getLanguage());
            trace.println("68008 ADDX carry chain verified");
            if (live) {
                serveLive(loadLivePreset(z80, image, preset, false));
                return;
            }
            createBoard(z80, image, staged != null, 2);
            FactoryPreset selected = factoryPreset(preset);
            bindDirectSlaveRam(selected);
            initializeFirmware();
            loadFactoryPreset(selected);
            boolean steady = preset.equals("6.2");
            savePages("", steady);
            RuntimeState stock = cases.isEmpty() ? null : runtimeState();
            RuntimeState edited = null;
            if (delayDelta != 0) {
                if (steady) changeParameter(0x239e0, 6, "Delay 1 L", delayDelta);
                else if (preset.equals("1.1")) changeParameter(0x22000, 4, "Pre-Delay", delayDelta);
                else throw new IllegalArgumentException("Use a catalog parameter probe for " + preset);
                savePages("-delay", steady);
                if (!cases.isEmpty()) edited = runtimeState();
            }
            for (RuntimeCase test : cases) captureRuntime(test, test.setting.equals("stock") ? stock : edited);
            checkDiagnostics(roms.resolve("480L-v410.zip"), z80);
        }
        println("Lexicon 480L preset and diagnostic WCS checks passed");
    }

    private static byte[] startupPage(Cpu slave) {
        for (int step = 0; step < STARTUP_SETTLE_STEPS; step++) slave.step();
        return readWcs(slave, slave.value(0x4000, 1) & 1);
    }
}
