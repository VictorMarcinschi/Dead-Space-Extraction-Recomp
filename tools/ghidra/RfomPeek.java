// Ghidra headless script: prints 32-bit words at addresses as hex, float and (if a pointer) target.
// For reading tunables found in analysis; output is game data, keep it in gamedata/.
//   ... -postScript RfomPeek.java <out file> <addr>[:count] ...
// @category RFOM
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;

import java.io.PrintWriter;

public class RfomPeek extends GhidraScript {
    @Override
    protected void run() throws Exception {
        String[] a = getScriptArgs();
        try (PrintWriter out = new PrintWriter(a[0], "UTF-8")) {
            for (int i = 1; i < a.length; i++) {
                String[] p = a[i].split(":");
                long ea = Long.parseLong(p[0].replaceFirst("^0[xX]", ""), 16);
                int n = p.length > 1 ? Integer.parseInt(p[1]) : 1;
                for (int k = 0; k < n; k++) {
                    Address at = toAddr(ea + 4L * k);
                    if (!currentProgram.getMemory().contains(at)) { out.println(at + "  unmapped"); continue; }
                    int v = currentProgram.getMemory().getInt(at);
                    out.println(String.format("%s  %08X  %g", at, v, Float.intBitsToFloat(v)));
                }
            }
        }
    }
}
