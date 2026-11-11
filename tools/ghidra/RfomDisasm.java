// Ghidra headless script: disassembly listing of address ranges (instructions with their bytes and
// the strings / pointers they reference). Output is game code: keep it in gamedata/.
//   ... -postScript RfomDisasm.java <out file> <start>[:<bytes>] ...   (default: the whole function)
// @category RFOM
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.Data;
import ghidra.program.model.listing.Function;
import ghidra.program.model.listing.Instruction;
import ghidra.program.model.symbol.Reference;

import java.io.PrintWriter;

public class RfomDisasm extends GhidraScript {
    @Override
    protected void run() throws Exception {
        String[] args = getScriptArgs();
        try (PrintWriter out = new PrintWriter(args[0], "UTF-8")) {
            for (int i = 1; i < args.length; i++) {
                String[] p = args[i].split(":");
                Address start = toAddr(Long.parseLong(p[0], 16));
                Address end;
                if (p.length > 1) end = start.add(Long.parseLong(p[1], 16) - 1);
                else {
                    Function f = getFunctionContaining(start);
                    end = f != null ? f.getBody().getMaxAddress() : start.add(0x200);
                    if (f != null) start = f.getEntryPoint();
                }
                Function f = getFunctionContaining(start);
                out.printf("// ===== %s @ %s%n", f != null ? f.getName() : "?", start);
                Address a = start;
                while (a.compareTo(end) <= 0) {
                    Instruction ins = getInstructionAt(a);
                    if (ins == null) {
                        out.printf("%s  %08X  .word%n", a, getInt(a));
                        a = a.add(4);
                        continue;
                    }
                    StringBuilder refs = new StringBuilder();
                    for (Reference r : ins.getReferencesFrom()) {
                        Address t = r.getToAddress();
                        Data d = getDataAt(t);
                        Function tf = getFunctionAt(t);
                        if (tf != null) refs.append(" ").append(tf.getName());
                        else if (d != null && d.hasStringValue()) refs.append(" \"").append(d.getValue()).append("\"");
                    }
                    out.printf("%s  %08X  %-40s%s%n", a, getInt(a), ins.toString(), refs.length() > 0 ? "  ;" + refs : "");
                    a = a.add(ins.getLength());
                }
            }
        }
    }
}
