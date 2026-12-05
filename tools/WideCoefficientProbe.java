// Execute the original Z80 coefficient packer in the V4.10 HSP runtime.
import ghidra.app.script.GhidraScript;
import ghidra.pcode.emu.PcodeEmulator;
import ghidra.pcode.exec.PcodeExecutorStatePiece.Reason;
import java.io.PrintWriter;
import java.nio.file.Files;
import java.nio.file.Path;

public class WideCoefficientProbe extends GhidraScript {
    private static final int PACKER = 0x0650;
    private static final int STACK = 0x1cf0;
    private static final int RETURN = 0x1e00;
    private static final int[] INPUTS = {
        0, 1, 15, 16, 0x0200, 0x0210, 0x21a0, 0x4880, 0x7fff, 0x8000, 0x9000, 0xfc00, 0xffff
    };

    private static byte[] word(int value) {
        return new byte[] {(byte) value, (byte) (value >>> 8)};
    }

    @Override
    public void run() throws Exception {
        var args = getScriptArgs();
        if (args.length != 2) {
            throw new IllegalArgumentException("Expected the local Z80 image and output CSV paths");
        }
        var language = currentProgram.getLanguage();
        byte[] image = Files.readAllBytes(Path.of(args[0]));
        try (var log = new PrintWriter(args[1])) {
            log.println("input_bc,word_1_coeff_n,word_2_coeff_n,magnitude_code");
            for (int input : INPUTS) {
                var thread = new PcodeEmulator(language).newThread();
                var state = thread.getState();
                state.setVar(toAddr(0), image.length, true, image);
                state.setVar(language.getRegister("BC"), word(input));
                state.setVar(language.getRegister("SP"), word(STACK));
                state.setVar(toAddr(STACK), 2, true, word(RETURN));
                thread.overrideCounter(toAddr(PACKER));
                for (int step = 0; step < 100 && thread.getCounter().getOffset() != RETURN; ++step) {
                    thread.stepInstruction();
                }
                if (thread.getCounter().getOffset() != RETURN) {
                    throw new IllegalStateException("Z80 packer failed to return");
                }
                byte[] packed = state.getVar(language.getRegister("BC"), Reason.INSPECT);
                int first = Byte.toUnsignedInt(packed[0]);
                int second = Byte.toUnsignedInt(packed[1]);
                int magnitude = (~first & 0x1f) | ((~second & 0x0f) << 5) | ((~second & 0xe0) << 4);
                if (magnitude != (input >>> 4)) {
                    throw new IllegalStateException("Coefficient mismatch for BC=" + Integer.toHexString(input));
                }
                log.printf("%04x,%02x,%02x,%03x%n", input, first, second, magnitude);
            }
        }
    }
}
