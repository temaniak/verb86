// Continue the stopped Hall Size host CPU up to its first slave SRAM access.
// The native word-clock run supplies the register/RAM deltas. Only retirement
// order is traced here; no bus acknowledge or HSP time is synthesized.
import ghidra.app.plugin.processors.sleigh.SleighLanguage;
import ghidra.app.script.GhidraScript;
import java.io.PrintWriter;
import java.nio.ByteBuffer;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.Arrays;

public class TraceHallPctl extends GhidraScript {
    private CachedPcodeCpu cpu;
    private SleighLanguage language;
    private byte[] memory;
    private PrintWriter trace;
    private String domain;
    private int steps;
    private static class Aperture extends RuntimeException { }

    private int reg(String name) {
        var r = language.getRegister(name);
        return cpu.register((int)r.getOffset(), r.getMinimumByteSize());
    }

    private void reg(String name, int value) {
        var r = language.getRegister(name);
        cpu.setRegister((int)r.getOffset(), r.getMinimumByteSize(), value);
    }

    private void port(String event, int address, int size, int value) {
        trace.printf("%s,%d,%06x,%s,%06x,%d,%x%n", domain, steps, cpu.pc(), event, address, size, value);
    }

    private void start(byte[] checkpoint) {
        memory = checkpoint.clone();
        var space = language.getProgramCounter().getAddress().getAddressSpace();
        int n = language.getRegisters().stream().filter(r -> r.getAddress().getAddressSpace().equals(space))
            .mapToInt(r -> r.getOffset() + r.getMinimumByteSize()).max().orElseThrow();
        cpu = new CachedPcodeCpu(language, null, memory, new byte[n], 0, new CachedPcodeCpu.Bus() {
            public void read(int a, int size) {
                if ("continuation".equals(domain) && cpu.pc() == 0x894c2 && a >= 0x60000 && a < 0xc0000)
                    addressEvent("object_rom_read", a, size);
                checkAperture(a, size, "slave_read_attempt");
            }
            public void write(int a, int size, int value) {
                if (a == 0xc0015 || a == 0x4000e || a == 0x4000f || a == 0xe450)
                    port("store", a, size, value);
                checkAperture(a, size, "slave_write_attempt");
            }
            public boolean userop(String name) { throw new IllegalStateException(name); }
        });
        steps = 0;
    }

    private void addressEvent(String kind, int address, int size) {
        trace.printf("%s,%d,%06x,%s,%06x,%d,%n", domain, steps, cpu.pc(), kind, address, size);
    }

    private void checkAperture(int address, int size, String kind) {
        if (address < 0x48000 || address >= 0x50000) return;
        // Record address/width only. The first byte cycle waits for DMAACK/.
        addressEvent(kind, address, size);
        throw new Aperture();
    }

    private void segment(int begin, int end) {
        cpu.jump(begin);
        for (int count = 0; count < 100 && cpu.pc() != end; count++) { steps++; cpu.step(); }
        if (cpu.pc() != end) throw new IllegalStateException("Boot PCTL fragment did not finish");
    }

    public void run() throws Exception {
        var args = getScriptArgs();
        Path probe = Path.of(args[1]);
        byte[] file = Files.readAllBytes(Path.of(args[0]).resolve("host.state"));
        int offset = file.length - 0x100000;
        if (offset < 4 || ByteBuffer.wrap(file).getInt(offset-4) != 0x100000)
            throw new IllegalArgumentException("Invalid host checkpoint");
        byte[] initial = Arrays.copyOfRange(file, offset, file.length);
        language = (SleighLanguage)currentProgram.getLanguage();
        try (var writer = new PrintWriter(Files.newBufferedWriter(probe.resolve("host-bus.csv")))) {
            trace = writer;
            trace.println("domain,guest_step,pc,operation,address,width,value");
            start(initial);
            domain = "boot";
            segment(0x88f5c, 0x88f6e); // ROM's initialization of the three shadows.
            for (int id : new int[]{1, 0}) { // Standby loader order for Large Hall.
                reg("D2", id);
                reg("D6", id / 2);
                reg("A3", ByteBuffer.wrap(memory).getInt(0xa8818 + 4*(id/2)));
                segment(0x891c8, 0x89202);
                segment(0x8928c, 0x8928e);
                segment(0x8929a, 0x892aa);
            }
            if (memory[0xe450] != initial[0xe450] || memory[0xc0015] != initial[0xc0015])
                throw new IllegalStateException("Staged checkpoint and original boot PCTL stores differ");
            domain = "continuation";
            start(initial);
            for (String line : Files.readAllLines(probe.resolve("stopped-ram.tsv"))) {
                var f = line.split("\t");
                memory[Integer.parseInt(f[0], 16)] = (byte)Integer.parseInt(f[1], 16);
            }
            for (String line : Files.readAllLines(probe.resolve("stopped-registers.tsv"))) {
                var f = line.split("\t");
                reg(f[0], Integer.parseUnsignedInt(f[1], 16));
            }
            cpu.jump(0x893c4);
            try {
                for (steps = 1; steps <= 2000; steps++) {
                    if (cpu.pc() == 0x98608 || cpu.pc() == 0x98614) {
                        port("kernel_boundary", reg("SP"), 0, 0);
                        int sp = reg("SP");
                        cpu.jump(ByteBuffer.wrap(memory).getInt(sp));
                        reg("SP", sp + 4);
                        reg("D0", 0); // Same single-task critical-section boundary as TracePreset.
                    } else {
                        if (cpu.pc() >= 0x894a6 && cpu.pc() <= 0x894f6)
                            trace.printf("%s,%d,%06x,instruction,,,%n", domain, steps, cpu.pc());
                        cpu.step();
                    }
                }
                throw new IllegalStateException("First slave access was not reached");
            } catch (Aperture stop) {
                if (cpu.pc() != 0x894c2) throw new IllegalStateException("Unexpected first slave access", stop);
            }
        }
        println("Hall PCTL continuation reached its first slave SRAM byte cycle");
    }
}
