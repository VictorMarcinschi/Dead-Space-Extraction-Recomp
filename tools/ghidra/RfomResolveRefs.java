// Ghidra headless script: resolves TOC-based addressing in every function and adds the missing
// references. PS3 code reaches globals and strings as r2 (TOC) -> pointer table -> target; the
// decompiler does not follow pointers loaded from the read-only tables, so Ghidra has no
// references to most globals. A per-function constant evaluator over P-code (r2 known; loads from
// read-only memory below 0x10000000 folded; COPY / INT_ADD / INT_SUB / INT_AND / INT_OR /
// INT_ZEXT / INT_SEXT / SUBPIECE / INT_LEFT on constants) gives the effective address of each
// LOAD / STORE; a READ / WRITE reference to it is added (an address constant that becomes an
// argument or a store value gets a DATA reference). Values are tracked along the function in
// address order and dropped at calls (r3-r12, r0) — loads through the constant tables are path
// independent, which is all this needs.
//
//   analyzeHeadless <dir> <project> -process game.elf -noanalysis
//       -scriptPath tools\ghidra -postScript RfomResolveRefs.java <toc hex>
// @category RFOM
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.lang.Register;
import ghidra.program.model.listing.Function;
import ghidra.program.model.listing.FunctionIterator;
import ghidra.program.model.listing.Instruction;
import ghidra.program.model.listing.InstructionIterator;
import ghidra.program.model.mem.Memory;
import ghidra.program.model.mem.MemoryBlock;
import ghidra.program.model.pcode.PcodeOp;
import ghidra.program.model.pcode.Varnode;
import ghidra.program.model.symbol.RefType;
import ghidra.program.model.symbol.ReferenceManager;
import ghidra.program.model.symbol.SourceType;

import java.util.HashMap;

public class RfomResolveRefs extends GhidraScript {
    Memory mem;
    long tocValue;
    Register r2;
    java.util.HashSet<String> volatileKeys = new java.util.HashSet<>();

    String key(Varnode v) { return (v.isRegister() ? "register" : v.isUnique() ? "unique" : "space" + v.getSpace()) + ":" + v.getOffset(); }

    boolean constMemory(long ea, int size) {
        if (ea < 0x10000 || ea >= 0x10000000L) return false;
        Address a = toAddr(ea);
        MemoryBlock b = mem.getBlock(a);
        return b != null && b.isInitialized() && !b.isWrite() && mem.contains(a.add(size - 1));
    }

    boolean mapped(long ea) {
        if (ea < 0x10000 || ea > 0xFFFFFFFFL) return false;
        return mem.contains(toAddr(ea));
    }

    Long value(Varnode v, HashMap<String, Long> regs) {
        if (v.isConstant()) return v.getOffset();
        if (v.isRegister() && v.getOffset() == r2.getOffset()) return tocValue;
        return regs.get(key(v));
    }

    @Override
    protected void run() throws Exception {
        tocValue = Long.parseLong(getScriptArgs()[0].replaceFirst("^0[xX]", ""), 16);
        mem = currentProgram.getMemory();
        r2 = currentProgram.getRegister("r2");
        for (String n : new String[] {"r0", "r3", "r4", "r5", "r6", "r7", "r8", "r9", "r10", "r11", "r12"}) {
            Register reg = currentProgram.getRegister(n);
            volatileKeys.add("register:" + reg.getOffset());
        }
        ReferenceManager rm = currentProgram.getReferenceManager();
        int added = 0, functions = 0;
        FunctionIterator fit = currentProgram.getFunctionManager().getFunctions(true);
        // optional second argument: a function address = debug mode (prints P-code and values, adds nothing)
        Address debugFn = getScriptArgs().length > 1 ? toAddr(Long.parseLong(getScriptArgs()[1].replaceFirst("^0[xX]", ""), 16)) : null;
        while (fit.hasNext() && !monitor.isCancelled()) {
            Function f = fit.next();
            if (debugFn != null && !f.getEntryPoint().equals(debugFn)) continue;
            functions++;
            HashMap<String, Long> regs = new HashMap<>();
            InstructionIterator ii = currentProgram.getListing().getInstructions(f.getBody(), true);
            while (ii.hasNext()) {
                Instruction ins = ii.next();
                for (PcodeOp op : ins.getPcode()) {
                    Varnode out = op.getOutput();
                    int opc = op.getOpcode();
                    Long r = null;
                    switch (opc) {
                        case PcodeOp.COPY: case PcodeOp.INT_ZEXT: r = value(op.getInput(0), regs); break;
                        case PcodeOp.INT_SEXT: {
                            Long a = value(op.getInput(0), regs);
                            if (a != null) { int bits = op.getInput(0).getSize() * 8; r = (a << (64 - bits)) >> (64 - bits); }
                            break;
                        }
                        case PcodeOp.INT_ADD: case PcodeOp.INT_SUB: case PcodeOp.INT_AND: case PcodeOp.INT_OR: case PcodeOp.INT_LEFT: {
                            Long a = value(op.getInput(0), regs), b = value(op.getInput(1), regs);
                            if (a != null && b != null)
                                r = opc == PcodeOp.INT_ADD ? a + b : opc == PcodeOp.INT_SUB ? a - b : opc == PcodeOp.INT_AND ? a & b
                                  : opc == PcodeOp.INT_OR ? a | b : a << b;
                            break;
                        }
                        case PcodeOp.SUBPIECE: {
                            Long a = value(op.getInput(0), regs), b = value(op.getInput(1), regs);
                            if (a != null && b != null) r = a >>> (8 * b);
                            break;
                        }
                        case PcodeOp.LOAD: case PcodeOp.STORE: {
                            Long ea = value(op.getInput(1), regs);
                            if (ea != null) {
                                long e = ea & 0xFFFFFFFFL;
                                int size = opc == PcodeOp.LOAD ? out.getSize() : op.getInput(2).getSize();
                                if (mapped(e)) {
                                    Address to = toAddr(e);
                                    if (rm.getReference(ins.getAddress(), to, 0) == null && rm.getReference(ins.getAddress(), to, 1) == null) {
                                        rm.addMemoryReference(ins.getAddress(), to, opc == PcodeOp.LOAD ? RefType.READ : RefType.WRITE, SourceType.ANALYSIS, 1);
                                        added++;
                                    }
                                    if (opc == PcodeOp.LOAD && constMemory(e, size)) {
                                        long v = size == 8 ? mem.getLong(to) : size == 4 ? mem.getInt(to) & 0xFFFFFFFFL
                                               : size == 2 ? mem.getShort(to) & 0xFFFFL : mem.getByte(to) & 0xFFL;
                                        r = v;
                                    }
                                }
                            }
                            break;
                        }
                        default: break;
                    }
                    if (opc == PcodeOp.CALL || opc == PcodeOp.CALLIND) {
                        // the callee may change r0, r3-r12 and temporaries; r14-r31 survive (ABI)
                        regs.keySet().removeIf(k -> !k.startsWith("register:") || volatileKeys.contains(k));
                        continue;
                    }
                    if (debugFn != null && ins.getAddress().getOffset() < f.getEntryPoint().getOffset() + 0x60)
                        println(ins.getAddress() + " " + ins + " | " + op + " => " + (r == null ? "?" : Long.toHexString(r)));
                    if (out != null) {
                        if (r != null) {
                            long masked = out.getSize() >= 8 ? r : r & ((1L << (out.getSize() * 8)) - 1);
                            regs.put(key(out), masked);
                        } else regs.remove(key(out));
                    }
                }
            }
            if ((functions & 1023) == 0) monitor.setMessage(functions + " functions, " + added + " refs");
        }
        println("RFOM: " + functions + " functions, " + added + " references added");
    }
}
