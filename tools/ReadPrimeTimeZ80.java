// Export the writable immediate values from the original Prime Time III overlay.
import ghidra.app.plugin.processors.sleigh.SleighLanguage;
import ghidra.app.script.GhidraScript;
import ghidra.program.model.lang.LanguageID;
import ghidra.program.util.DefaultLanguageService;
import java.io.DataOutputStream;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.Arrays;

public class ReadPrimeTimeZ80 extends GhidraScript {
    public void run() throws Exception {
        String[] args = getScriptArgs();
        Path snapshot = Path.of(args[0]), output = Path.of(args[1]);
        var language = (SleighLanguage)DefaultLanguageService.getLanguageService()
            .getLanguage(new LanguageID("z80:LE:16:default"));
        byte[] source = Files.readAllBytes(snapshot.resolve("z80-0.state"));
        byte[] memory = Arrays.copyOfRange(source, source.length - 65536, source.length);
        var cpu = new CachedPcodeCpu(language, null, memory, new byte[256], 0, null);
        cpu.startPreparation(false);
        // The modulation setup writes these immediate bytes with LD (nn),A.
        // Each pair serves the same branch in the rising and falling loops.
        int[][] stores = {{0x0d28, 0x0d68}, {0x0cf8, 0x0d6e}, {0x0cd8, 0x0d89}, {0x0cef, 0x0d9f},
                          {0x0d2b, 0x0f0b}, {0x0cfb, 0x0f11}, {0x0cdb, 0x0f2c}, {0x0cf2, 0x0f42}};
        for (int[] entry : stores) {
            int store = entry[0], instruction = entry[1];
            if (cpu.value(store, 1) != 0x32 || cpu.value(store + 1, 2) != instruction + 1)
                throw new IllegalStateException("Prime Time operand store differs at " + Integer.toHexString(store));
            cpu.prepareZ80Immediate(instruction);
        }
        try (var stream = new DataOutputStream(Files.newOutputStream(output.resolve("z80-controls.pcode")))) {
            cpu.writeCode(stream);
        }
        println("Prime Time III Z80 translation complete");
    }
}
