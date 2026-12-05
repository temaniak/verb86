// Seed known routines from the V4.10 reset vector and verified loader trace.
import ghidra.app.script.GhidraScript;
import ghidra.program.model.symbol.SourceType;
public class SeedLexicon extends GhidraScript {
    public void run() throws Exception {
        boolean host = currentProgram.getName().startsWith("host-");
        long[] addrs = host ? new long[]{0x66eae, 0x7b04e, 0x87c98, 0x8983e} : new long[]{0, 0x0180};
        String[] names = host ? new String[]{"reset_entry","hsp_program_load","resolve_hsp_program","copy_to_slave"} : new String[]{"reset_entry","command_1_load_wcs"};
        for (int i = 0; i < addrs.length; i++) {
            var a = toAddr(addrs[i]);
            currentProgram.getSymbolTable().createLabel(a, names[i], SourceType.USER_DEFINED);
            disassemble(a);
            println(names[i] + " @ " + a + ": " + getInstructionAt(a));
        }
    }
}
