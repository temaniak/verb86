// Decode the reset driver's executed ROM pages for the private two-clock test.
import ghidra.app.script.GhidraScript;
import ghidra.app.plugin.processors.sleigh.SleighLanguage;
import ghidra.program.model.lang.LanguageID;
import ghidra.program.util.DefaultLanguageService;
import java.io.*;
import java.nio.file.*;
import java.util.Arrays;

public class TraceHallClockCoverage extends GhidraScript {
    public void run() throws Exception {
        String[] args = getScriptArgs();
        Path out = Path.of(args[1]);
        if (args.length > 2) {
            var z80 = (SleighLanguage)DefaultLanguageService.getLanguageService()
                .getLanguage(new LanguageID("z80:LE:16:default"));
            for (int id=0; id<2; ++id) {
                String name = args[2]+"-hsp"+id;
                var cpu = core(z80, Files.readAllBytes(out.resolve(name+".ram")));
                cpu.startPreparation(); // Decode the actual currently loaded Z80 overlay.
                save(cpu, out.resolve(name+".pcode"));
            }
            println("Hall live Z80 translation complete");
            return;
        }
        byte[] file = Files.readAllBytes(Path.of(args[0]).resolve("host.state"));
        byte[] ram = Arrays.copyOfRange(file, file.length-0x100000, file.length);
        var lang = (SleighLanguage) currentProgram.getLanguage();
        var cpu = core(lang, ram);
        cpu.startPreparation();
        for (String line : Files.readAllLines(out.resolve("driver-pcs.txt")))
            cpu.prepareInstruction(Integer.parseInt(line, 16));
        save(cpu, out.resolve("reset-driver.pcode"));
        println("Hall reset driver translation complete");
    }

    private CachedPcodeCpu core(SleighLanguage lang, byte[] ram) {
        var space = lang.getProgramCounter().getAddress().getAddressSpace();
        int n = lang.getRegisters().stream().filter(r -> r.getAddress().getAddressSpace().equals(space))
            .mapToInt(r -> r.getOffset()+r.getMinimumByteSize()).max().orElseThrow();
        return new CachedPcodeCpu(lang, null, ram, new byte[n], 0, new CachedPcodeCpu.Bus() {
            public void read(int a, int w) {}
            public void write(int a, int w, int v) {}
            public boolean userop(String name) { throw new IllegalStateException(name); }
        });
    }
    private void save(CachedPcodeCpu cpu, Path target) throws Exception {
        try (var stream = new DataOutputStream(new BufferedOutputStream(Files.newOutputStream(target)))) {
            cpu.writeCode(stream);
        }
    }
}
