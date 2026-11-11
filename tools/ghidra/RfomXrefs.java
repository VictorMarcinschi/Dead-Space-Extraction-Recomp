// Ghidra headless script: reference queries. Output may contain game strings: keep it in gamedata/.
//   ... -postScript RfomXrefs.java <out file> from <fn addr>...   references a function makes to
//                                                                data (globals, strings, tables)
//   ... -postScript RfomXrefs.java <out file> to <addr>[:len]...   functions that read / write it
// @category RFOM
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.Data;
import ghidra.program.model.listing.Function;
import ghidra.program.model.listing.Instruction;
import ghidra.program.model.listing.InstructionIterator;
import ghidra.program.model.symbol.Reference;

import java.io.PrintWriter;
import java.util.TreeMap;

public class RfomXrefs extends GhidraScript {
    String describe(Address a) {
        Data d = getDataContaining(a);
        if (d != null && d.hasStringValue()) return "\"" + String.valueOf(d.getValue()).replace("\n", "\\n") + "\"";
        if (d != null && d.isPointer() && d.getValue() instanceof Address) {
            Address t = (Address) d.getValue();
            Data td = getDataAt(t);
            return "-> " + t + (td != null && td.hasStringValue() ? " \"" + td.getValue() + "\"" : "");
        }
        return "";
    }

    @Override
    protected void run() throws Exception {
        String[] args = getScriptArgs();
        try (PrintWriter out = new PrintWriter(args[0], "UTF-8")) {
            boolean from = args[1].equals("from");
            for (int i = 2; i < args.length; i++) {
                String[] part = args[i].split(":");
                Address a = toAddr(Long.parseLong(part[0].replaceFirst("^0[xX]", ""), 16));
                if (from) {
                    Function f = getFunctionContaining(a);
                    if (f == null) { out.println("// no function at " + a); continue; }
                    out.println("// ===== " + f.getName() + " @ " + f.getEntryPoint());
                    InstructionIterator ii = currentProgram.getListing().getInstructions(f.getBody(), true);
                    while (ii.hasNext()) {
                        Instruction ins = ii.next();
                        for (Reference r : ins.getReferencesFrom()) {
                            if (r.getReferenceType().isFlow() || r.getToAddress().getOffset() < 0x00670000L) continue;
                            if (r.getToAddress().getOffset() >= 0x006B5648L && r.getToAddress().getOffset() < 0x006B8830L) continue;  // TOC slots
                            out.println("  " + ins.getAddress() + "  " + r.getReferenceType() + " " + r.getToAddress() + "  " + describe(r.getToAddress()) + "   | " + ins);
                        }
                    }
                } else {
                    long len = part.length > 1 ? Long.parseLong(part[1], 16) : 1;
                    out.println("// ===== " + a + " len " + len + "  " + describe(a));
                    TreeMap<String, String> hits = new TreeMap<>();
                    for (long k = 0; k < len; k++) {
                        for (Reference r : getReferencesTo(a.add(k))) {
                            Function f = getFunctionContaining(r.getFromAddress());
                            String fn = f == null ? "?" : f.getName() + "@" + f.getEntryPoint();
                            hits.merge(r.getFromAddress() + " +" + k, r.getReferenceType() + " in " + fn, (x, y) -> x);
                        }
                    }
                    hits.forEach((k, v) -> out.println("  " + k + "  " + v));
                }
            }
        }
    }
}
