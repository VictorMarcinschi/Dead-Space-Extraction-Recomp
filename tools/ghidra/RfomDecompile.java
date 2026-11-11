// Ghidra headless script: writes the decompiled C of the given functions (hex addresses) to a
// file, with each function's name and callers. Output contains game code: keep it in gamedata/.
//
//   analyzeHeadless <project dir> <project> -process game.elf -noanalysis -readOnly
//       -scriptPath tools\ghidra -postScript RfomDecompile.java <out file> <addr> [<addr> ...]
// @category RFOM
import ghidra.app.decompiler.DecompInterface;
import ghidra.app.decompiler.DecompileResults;
import ghidra.app.script.GhidraScript;
import ghidra.program.model.listing.Function;
import ghidra.program.model.symbol.Reference;

import java.io.PrintWriter;
import java.util.TreeSet;

public class RfomDecompile extends GhidraScript {
    @Override
    protected void run() throws Exception {
        String[] args = getScriptArgs();
        if (args.length < 2) { printerr("usage: RfomDecompile.java <out file> <addr>..."); return; }
        DecompInterface d = new DecompInterface();
        d.openProgram(currentProgram);
        try (PrintWriter out = new PrintWriter(args[0], "UTF-8")) {
            for (int i = 1; i < args.length; i++) {
                Function f = getFunctionContaining(toAddr(Long.parseLong(args[i].replaceFirst("^0[xX]", ""), 16)));
                if (f == null) { out.println("// no function at " + args[i] + "\n"); continue; }
                TreeSet<String> callers = new TreeSet<>();
                for (Reference r : getReferencesTo(f.getEntryPoint())) {
                    Function c = getFunctionContaining(r.getFromAddress());
                    if (c != null) callers.add(c.getName() + "@" + c.getEntryPoint());
                }
                out.println("// ===== " + f.getName() + " @ " + f.getEntryPoint() + " (" + f.getBody().getNumAddresses() + " bytes), callers: " + callers);
                DecompileResults res = d.decompileFunction(f, 120, monitor);
                out.println(res.decompileCompleted() ? res.getDecompiledFunction().getC() : "// decompile failed: " + res.getErrorMessage());
            }
        }
        d.dispose();
    }
}
