// Ghidra headless script: finds aligned 32-bit words in memory (e.g. a function address inside its
// .opd descriptor) and the code that references each occurrence, directly or through one pointer
// (TOC slot -> descriptor). Output names functions and addresses only.
//   ... -postScript RfomFindWord.java <out file> <hex value> [<hex value> ...]
// @category RFOM
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.Function;
import ghidra.program.model.symbol.Reference;

import java.io.PrintWriter;

public class RfomFindWord extends GhidraScript {
    void refs(PrintWriter out, Address a, String indent, int depth) {
        for (Reference r : getReferencesTo(a)) {
            Function f = getFunctionContaining(r.getFromAddress());
            out.println(indent + r.getFromAddress() + " " + r.getReferenceType() + (f == null ? "" : " in " + f.getName() + "@" + f.getEntryPoint()));
            if (f == null && depth > 0) refs(out, r.getFromAddress(), indent + "  ", depth - 1);
        }
    }

    @Override
    protected void run() throws Exception {
        String[] a = getScriptArgs();
        try (PrintWriter out = new PrintWriter(a[0], "UTF-8")) {
            for (int i = 1; i < a.length; i++) {
                long v = Long.parseLong(a[i].replaceFirst("^0[xX]", ""), 16);
                byte[] pat = {(byte) (v >> 24), (byte) (v >> 16), (byte) (v >> 8), (byte) v};
                out.println("// ===== " + String.format("%08X", v));
                Address at = currentProgram.getMinAddress();
                while (at != null) {
                    Address hit = currentProgram.getMemory().findBytes(at, pat, null, true, monitor);
                    if (hit == null) break;
                    if ((hit.getOffset() & 3) == 0) {
                        out.println("  word at " + hit);
                        refs(out, hit, "    ", 2);
                        // a TOC / table slot holding the address of this word
                        long h = hit.getOffset();
                        byte[] p2 = {(byte) (h >> 24), (byte) (h >> 16), (byte) (h >> 8), (byte) h};
                        Address s = currentProgram.getMinAddress();
                        while (s != null) {
                            Address slot = currentProgram.getMemory().findBytes(s, p2, null, true, monitor);
                            if (slot == null) break;
                            if ((slot.getOffset() & 3) == 0) { out.println("    slot " + slot); refs(out, slot, "      ", 1); }
                            s = slot.add(1);
                        }
                    }
                    at = hit.add(1);
                }
            }
        }
    }
}
