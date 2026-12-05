// Isolated 68008 bus evidence for the frozen Hall 37 -> 38 m transition.
// Only fetch widths and data accesses are logged. No cycle or audio is generated.
import ghidra.app.plugin.processors.sleigh.SleighLanguage;
import ghidra.app.script.GhidraScript;
import ghidra.app.util.PseudoDisassembler;
import ghidra.program.model.lang.LanguageID;
import ghidra.program.util.DefaultLanguageService;
import java.io.PrintWriter;
import java.nio.ByteBuffer;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.Arrays;

public class TraceHallIrqPhase extends GhidraScript {
    private CachedPcodeCpu cpu;
    private SleighLanguage language;
    private PseudoDisassembler disasm;
    private byte[] memory;
    private PrintWriter out;
    private String part;

    private void event(String kind, int address, int width) {
        out.printf("%s,%06x,%s,%06x,%d%n", part, cpu.pc(), kind, address, width);
    }

    private void fresh(byte[] image) {
        memory = image.clone();
        cpu = new CachedPcodeCpu(language, null, memory, registerBank(language), 0, new CachedPcodeCpu.Bus() {
            public void read(int a, int w) { if (part != null) event("read", a, w); }
            public void write(int a, int w, int value) { if (part != null) event("write", a, w); }
            public boolean userop(String name) { throw new IllegalStateException(name); }
        });
    }

    private byte[] registerBank(SleighLanguage lang) {
        var space = lang.getProgramCounter().getAddress().getAddressSpace();
        int size = lang.getRegisters().stream().filter(r -> r.getAddress().getAddressSpace().equals(space))
            .mapToInt(r -> r.getOffset() + r.getMinimumByteSize()).max().orElseThrow();
        return new byte[size];
    }

    private byte[] savedMemory(Path file, int size) throws Exception {
        byte[] all = Files.readAllBytes(file);
        int offset = all.length - size;
        if (offset < 4 || ByteBuffer.wrap(all).getInt(offset-4) != size)
            throw new IllegalArgumentException("Invalid checkpoint " + file);
        return Arrays.copyOfRange(all, offset, all.length);
    }

    private void grantCases(Path probe, Path output) throws Exception {
        var z80 = (SleighLanguage)DefaultLanguageService.getLanguageService()
            .getLanguage(new LanguageID("z80:LE:16:default"));
        var input = savedMemory(probe.resolve("word-clock-input/z80-0.state"), 65536);
        if (input[0xc] != 0x32 || input[0xd] != 0 || input[0xe] != 0x40)
            throw new IllegalStateException("Expected LD (0x4000),A in the reset image");
        try (var log = new PrintWriter(Files.newBufferedWriter(output.resolve("grant-cases.csv")))) {
            log.println("request_96mhz,operation,pc,address,value,grant_z80_t");
            // Both inputs are delays relative to the first Z80 opcode. Bracket
            // one whole asynchronous 8 MHz phase at each candidate delay.
            for (int clocks : new int[]{160, 188}) {
                for (int phase : new int[]{0, 12})
                    grantAt(z80, input, 12*clocks + phase, log);
            }
        }
    }

    private void grantAt(SleighLanguage z80, byte[] image, int request, PrintWriter log) {
        var slave = new TracePreset.Cpu(z80, true, "I", "R", "SP", "A", "F");
        slave.put(0, image);
        slave.useCachedPcode(image.length);
        slave.jump(0);
        slave.watch(a -> a == 0x4000 || a == 0x4001, w ->
            log.printf("%d,strobe,%04x,%04x,%02x,%n", request, w.pc(), w.address(), w.bytes()[0] & 255));
        int t = 0;
        for (int step = 0; step < 32; step++) {
            int pc = slave.pc(), op = slave.value(pc, 1);
            slave.step();
            int duration = TracePreset.z80Ticks(slave, pc, op, slave.pc());
            t += duration;
            if (request >= 25*t) continue;
            // The chosen requests fall inside a single-cycle XOR A or the
            // final 3-T memory-write cycle of LD (nn),A, before the final T.
            // Completion is common to both machine- and instruction-boundary
            // grant rules at these placements. No half-cycle pin is asserted.
            boolean single = op == 0xaf && duration == 4;
            boolean finalWrite = op == 0x32 && duration == 13 && request >= 25*(t-3);
            if ((!single && !finalWrite) || request >= 25*(t-1))
                throw new IllegalStateException("Request crossed an unresolved machine-cycle boundary");
            log.printf("%d,conditional_grant,%04x,049b00,,%d%n", request, slave.pc(), t);
            return;
        }
        throw new IllegalStateException("Grant request was not reached");
    }

    private void reg(String name, int value) {
        var r = language.getRegister(name);
        cpu.setRegister((int)r.getOffset(), r.getMinimumByteSize(), value);
    }

    private void runTo(int begin, int end) throws Exception {
        cpu.jump(begin);
        for (int step = 0; cpu.pc() != end && step < 1024; step++) {
            if (part != null) {
                var inst = disasm.disassemble(toAddr(cpu.pc()));
                event("instruction", cpu.pc(), inst.getLength());
            }
            cpu.step();
        }
        if (cpu.pc() != end) throw new IllegalStateException("Did not reach " + Integer.toHexString(end));
    }

    private int vector(int number) {
        return ByteBuffer.wrap(memory).getInt(4 * number);
    }

    public void run() throws Exception {
        var args = getScriptArgs();
        var probe = Path.of(args[0]);
        var output = Path.of(args[1]);
        var stopped = savedMemory(probe.resolve("word-clock-input/host.state"), 0x100000);
        for (String line : Files.readAllLines(probe.resolve("stopped-ram.tsv"))) {
            var f = line.split("\t");
            stopped[Integer.parseInt(f[0], 16)] = (byte)Integer.parseInt(f[1], 16);
        }
        language = (SleighLanguage) currentProgram.getLanguage();
        disasm = new PseudoDisassembler(currentProgram);
        fresh(stopped);
        runTo(0x66e38, 0x66e5c); // Original power-up vector installer, on a private copy.
        int[] numbers = {32, 33, 66, 68, 69};
        int irq2 = vector(66), trap0 = vector(32);
        try (var vectors = new PrintWriter(Files.newBufferedWriter(output.resolve("vectors.csv")))) {
            vectors.println("number,frozen,boot_result");
            for (int v : numbers)
                vectors.printf("%d,%06x,%06x%n", v, ByteBuffer.wrap(stopped).getInt(4*v), vector(v));
        }
        if (irq2 != 0x673ae || trap0 != 0x60118) throw new IllegalStateException("Unexpected original vectors");
        try (var writer = new PrintWriter(Files.newBufferedWriter(output.resolve("irq-bus.csv")))) {
            out = writer;
            out.println("segment,pc,operation,address,width");
            fresh(stopped);
            // Scratch supervisor stack in the diagnostic clone. Stop before the missing
            // RTOS root can be dereferenced. Do not copy the power-up vector page into RAM.
            reg("SP", 0xb400);
            part = "irq2";
            runTo(irq2, 0x673b2);
            if (ByteBuffer.wrap(memory).getShort(cpu.pc()) != 0x4e40) throw new IllegalStateException("Expected TRAP 0");
            event("instruction", cpu.pc(), 2);
            // Explicit exception bus traffic. Stack addresses are scratch, only widths count.
            event("trap_frame", 0xb3f6, 6);
            event("vector_read", 32*4, 4);
            reg("SP", 0xb3f6);
            runTo(trap0, 0x601de);  // 601dc has read the actual root slot at 0x100.
            var a6 = language.getRegister("A6");
            if (cpu.register((int)a6.getOffset(), 4) != 0) throw new IllegalStateException("Root is now populated");

            fresh(stopped);
            reg("SP", 0xb400);
            part = "timer_entry";
            runTo(0x671b4, 0x671b8);
            // Both fragments are compulsory for this timer. No time is charged
            // for TRAP 1, the exception frames or TRAP 0 (tick).
            runTo(0x671ba, 0x671be);
            fresh(stopped);
            part = "timer_dispatch";
            memory[0x40005] = 8; // This branch tests the recorded timer cause in isolation.
            memory[0x44005] = 0;
            runTo(0x671be, 0x6732c);
            fresh(stopped);
            part = "timer_body";
            // All output peak bytes at this archived tick are zero. Test the same arm
            // as Controller::timer; omit the acknowledge, kernel and dispatcher overhead.
            if (memory[0xc0003] != 0 || memory[0xc0004] != 0) throw new IllegalStateException("Different peak data");
            runTo(0x6732e, 0x671be);
            part = null;
        }
        grantCases(probe, output);
        println("Hall IRQ phase bus evidence complete");
    }
}
