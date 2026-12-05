// Compare the staged Hall IRQ entry with the original 68008 boot code.
import ghidra.app.script.GhidraScript;
import java.io.PrintWriter;
import java.nio.ByteBuffer;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.Arrays;

public class TraceHallKernelRoot extends GhidraScript {
    private PrintWriter log;

    private byte[] memory(Path state) throws Exception {
        byte[] file = Files.readAllBytes(state.resolve("host.state"));
        int start = file.length - 0x100000;
        if (start < 4 || ByteBuffer.wrap(file).getInt(start - 4) != 0x100000)
            throw new IllegalArgumentException("Invalid checkpoint " + state);
        return Arrays.copyOfRange(file, start, file.length);
    }

    private byte[] stopped(byte[] base, Path delta) throws Exception {
        byte[] result = base.clone();
        for (String line : Files.readAllLines(delta)) {
            var pair = line.split("\t");
            result[Integer.parseInt(pair[0], 16)] = (byte)Integer.parseInt(pair[1], 16);
        }
        return result;
    }

    private TracePreset.Cpu cpu(byte[] image) {
        var host = new TracePreset.Cpu(currentProgram.getLanguage(), false);
        host.put(0, image);
        host.useCachedPcode(image.length);
        return host;
    }

    private void event(String arm, String op, int pc, int address, int value) {
        log.printf("%s,%s,%06x,%06x,%08x%n", arm, op, pc, address, value);
    }

    // Both invocations enter a supervisor TRAP 0. SLEIGH delegates TRAP to
    // a userop. Form the six-byte 68008 frame and fetch the actual RAM vector.
    private void trap0(TracePreset.Cpu host) {
        if (host.value(host.pc(), 2) != 0x4e40 || host.register("SVF") != 1)
            throw new IllegalStateException("Expected a supervisor TRAP 0");
        int sr = host.register("TF") << 15 | 0x2000 | host.register("IPL") << 8 |
            host.register("XF") << 4 | host.register("NF") << 3 | host.register("ZF") << 2 |
            host.register("VF") << 1 | host.register("CF");
        int frame = host.register("SP") - 6;
        host.put(frame, sr, 2);
        host.put(frame + 2, host.pc() + 2, 4);
        host.setRegister("SP", frame);
        host.setRegister("TF", 0);
        host.jump(host.value(0x80, 4));
    }

    private void irq(String name, byte[] image) {
        var host = cpu(image);
        int vector = host.value(0x108, 4);
        event(name, "irq2_vector", 0, 0x108, vector);
        if (vector == 0) return;
        // The prefix never reads the interrupted task frame. Use the original
        // reset SSP in this private CPU; this does not time an interrupt.
        host.setRegister("SP", host.value(0x60000, 4));
        host.setRegister("SVF", 1);
        host.setRegister("IPL", 2);
        host.jump(vector);
        host.stepTo(0x673b2, 4);
        event(name, "trap0_vector", host.pc(), 0x80, host.value(0x80, 4));
        trap0(host);
        host.stepTo(0x601dc, 16);
        for (String kind : new String[]{"configuration", "workspace"}) {
            int address = host.register("A6"), pc = host.pc();
            host.step();
            event(name, kind, pc, address, host.register("A6"));
        }
        if (host.pc() != 0x601e0) throw new IllegalStateException("Unexpected IRQ prefix");
        int maskAt = host.register("A6") + 0xfa;
        host.step();
        event(name, "loaded_sr", 0x601e0, maskAt, host.register("SR"));
    }

    private void reference(byte[] fixture) {
        byte[] cold = new byte[fixture.length];
        System.arraycopy(fixture, 0x20000, cold, 0x20000, 0x20000);
        System.arraycopy(fixture, 0x60000, cold, 0x60000, 0x60000);
        var host = cpu(cold);
        host.jump(host.value(0x60004, 4));
        host.stepTo(0x66eb8, 2); // Original reset SR and SSP. Skip board self-test.
        host.jump(0x66f40); // JSR to the vector installer, including its actual return.
        for (int step = 0; host.pc() != 0x66f46 && step < 600; step++) {
            int pc = host.pc(), src = host.register("A0"), dst = host.register("A1");
            host.step();
            if (pc == 0x66e48 && (dst == 0x80 || dst == 0x100 || dst == 0x108)) {
                event("boot", "vector_source", pc, src, host.value(src, 4));
                event("boot", "vector_store", pc, dst, host.value(dst, 4));
            }
        }
        if (host.pc() != 0x66f46) throw new IllegalStateException("Vector installer did not return");
        host.stepTo(0x66f58, 4);
        if (host.register("D0") != 0x30) throw new IllegalStateException("Expected kernel initialization");
        trap0(host);
        // Stop when the ROM has also applied any configured IRQ mask override.
        // This reference never patches the live snapshot or schedules a task.
        host.stepTo(0x60f96, 50000);
        int maskAt = host.register("A6") + 0xfa;
        host.step();
        event("boot", "kernel_sr_store", 0x60f96, maskAt, host.value(maskAt, 2));
        host.stepTo(0x60fbc, 16);
        irq("boot_mask_reference", host.get(0, cold.length));
    }

    public void run() throws Exception {
        var args = getScriptArgs();
        var probe = Path.of(args[0]);
        var out = Path.of(args[1]);
        var old = memory(probe.resolve("word-clock-input"));
        var fixed = memory(Path.of(args[3]));
        try (var writer = new PrintWriter(Files.newBufferedWriter(out.resolve("kernel-entry.csv")))) {
            log = writer;
            log.println("arm,operation,pc,address,value");
            reference(old);
            irq("working_candidate", memory(Path.of(args[2])));
            irq("archived_stop", stopped(old, probe.resolve("stopped-ram.tsv")));
            irq("patched_start", fixed);
            irq("patched_stop", stopped(fixed, out.resolve("patched-stop-ram.tsv")));
        }
        println("Hall kernel root comparison complete");
    }
}
