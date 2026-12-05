// Translate the two step sizes written by Doppler to the right Z80 overlay.
import ghidra.app.plugin.processors.sleigh.SleighLanguage;
import ghidra.app.script.GhidraScript;
import ghidra.program.model.lang.LanguageID;
import ghidra.program.util.DefaultLanguageService;
import java.io.DataOutputStream;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.Arrays;

public class ReadDopplerZ80 extends GhidraScript {
    public void run() throws Exception {
        String[] args = getScriptArgs();
        Path snapshot = Path.of(args[0]), output = Path.of(args[1]);
        var language = (SleighLanguage)DefaultLanguageService.getLanguageService()
            .getLanguage(new LanguageID("z80:LE:16:default"));
        byte[] source = Files.readAllBytes(snapshot.resolve("z80-1.state"));
        byte[] memory = Arrays.copyOfRange(source, source.length - 65536, source.length);
        var cpu = new CachedPcodeCpu(language, null, memory, new byte[256], 0, null);
        cpu.startPreparation(false);
        for (int store : new int[]{0x1071, 0x1096, 0x1128}) {
            if (cpu.value(store, 3) != 0x10d232)
                throw new IllegalStateException("Missing Doppler step store at " + Integer.toHexString(store));
        }
        for (int[] patch : new int[][]{{0x10d1, 0xd6}, {0x1145, 0xd6}, {0x11fc, 0xc6}, {0x1276, 0xc6}}) {
            if (cpu.value(patch[0], 1) != patch[1])
                throw new IllegalStateException("Unexpected Doppler SUB/ADD opcode at " + Integer.toHexString(patch[0]));
            for (int step : new int[]{1, 8}) {
                cpu.put(patch[0] + 1, new byte[]{(byte)step});
                cpu.prepareInstruction(patch[0]);
            }
        }
        try (var stream = new DataOutputStream(Files.newOutputStream(output.resolve("z80-controls.pcode")))) {
            cpu.writeCode(stream);
        }
        println("Doppler Z80 translation complete");
    }
}
