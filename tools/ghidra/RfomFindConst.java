// Ghidra headless script: finds where code builds given 32-bit constants (PowerPC builds them with
// lis + ori / addi, so a plain scalar search misses them). Per-function constant evaluation over
// P-code as in RfomResolveRefs (r2 = TOC). Matches: value == target, or for RSX method headers
// "m<method hex>" any (count << 18) | method with count 1..64 (also with the non-increment flag).
//
//   ... -postScript RfomFindConst.java <out file> <toc hex> <target> [<target> ...]
//       target: hex value (e.g. 0x00180208) or m<method> (e.g. m0208)
// @category RFOM
import ghidra.app.script.GhidraScript;
import ghidra.program.model.listing.Function;
import ghidra.program.model.listing.FunctionIterator;
import ghidra.program.model.listing.Instruction;
import ghidra.program.model.listing.InstructionIterator;
import ghidra.program.model.pcode.PcodeOp;
import ghidra.program.model.pcode.Varnode;

import java.io.PrintWriter;
import java.util.HashMap;
import java.util.HashSet;

public class RfomFindConst extends GhidraScript {
    long toc;
    int r2off;

    String key(Varnode v) { return (v.isRegister() ? "r" : v.isUnique() ? "u" : "s") + v.getOffset(); }
    Long val(Varnode v, HashMap<String, Long> regs) {
        if (v.isConstant()) return v.getOffset();
        if (v.isRegister() && v.getOffset() == r2off) return toc;
        return regs.get(key(v));
    }

    @Override
    protected void run() throws Exception {
        String[] a = getScriptArgs();
        toc = Long.parseLong(a[1].replaceFirst("^0[xX]", ""), 16);
        r2off = (int) currentProgram.getRegister("r2").getOffset();
        HashSet<Long> exact = new HashSet<>();
        HashSet<Long> methods = new HashSet<>();
        for (int i = 2; i < a.length; i++) {
            if (a[i].startsWith("m")) methods.add(Long.parseLong(a[i].substring(1), 16));
            else exact.add(Long.parseLong(a[i].replaceFirst("^0[xX]", ""), 16));
        }
        int hits = 0;
        try (PrintWriter out = new PrintWriter(a[0], "UTF-8")) {
            FunctionIterator fit = currentProgram.getFunctionManager().getFunctions(true);
            while (fit.hasNext() && !monitor.isCancelled()) {
                Function f = fit.next();
                HashMap<String, Long> regs = new HashMap<>();
                InstructionIterator ii = currentProgram.getListing().getInstructions(f.getBody(), true);
                while (ii.hasNext()) {
                    Instruction ins = ii.next();
                    for (PcodeOp op : ins.getPcode()) {
                        Varnode o = op.getOutput();
                        if (o == null) continue;
                        Long r = null;
                        int c = op.getOpcode();
                        if (c == PcodeOp.COPY || c == PcodeOp.INT_ZEXT) r = val(op.getInput(0), regs);
                        else if (c == PcodeOp.INT_SEXT) {
                            Long x = val(op.getInput(0), regs);
                            if (x != null) { int b = op.getInput(0).getSize() * 8; r = (x << (64 - b)) >> (64 - b); }
                        } else if (c == PcodeOp.INT_ADD || c == PcodeOp.INT_OR || c == PcodeOp.INT_LEFT || c == PcodeOp.INT_AND || c == PcodeOp.INT_XOR) {
                            Long x = val(op.getInput(0), regs), y = val(op.getInput(1), regs);
                            if (x != null && y != null)
                                r = c == PcodeOp.INT_ADD ? x + y : c == PcodeOp.INT_OR ? x | y : c == PcodeOp.INT_LEFT ? x << y : c == PcodeOp.INT_AND ? x & y : x ^ y;
                        } else if (c == PcodeOp.SUBPIECE) {
                            Long x = val(op.getInput(0), regs), y = val(op.getInput(1), regs);
                            if (x != null && y != null) r = x >>> (8 * y);
                        }
                        if (r == null) { regs.remove(key(o)); continue; }
                        long v = r & 0xFFFFFFFFL;
                        regs.put(key(o), r);
                        if (!o.isRegister()) continue;
                        boolean match = exact.contains(v);
                        long m = v & 0xFFFF, n = (v >> 18) & 0x7FF;
                        if (!match && methods.contains(m) && ((v >> 16) & 3) == 0 && n >= 1 && n <= 64 && (v & 0xBFE00000L) == 0) match = true;
                        if (match) {
                            out.println(String.format("%s  %08X  %-40s | %s", ins.getAddress(), v, f.getName() + "@" + f.getEntryPoint(), ins));
                            hits++;
                        }
                    }
                }
            }
        }
        println("RFOM: " + hits + " hits");
    }
}
