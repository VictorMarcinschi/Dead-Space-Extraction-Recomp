// Ghidra headless script: lists memory blocks; with "constlow" as argument, marks every
// initialized block below 0x10000000 read-only (game.elf's TOC and pointer tables never change at
// run time; read-only lets the decompiler fold loads through them into addresses and strings).
//
//   analyzeHeadless <dir> <project> -process game.elf -noanalysis
//       -scriptPath tools\ghidra -postScript RfomBlocks.java [constlow]
// @category RFOM
import ghidra.app.script.GhidraScript;
import ghidra.program.model.mem.MemoryBlock;

public class RfomBlocks extends GhidraScript {
    @Override
    protected void run() throws Exception {
        boolean constLow = getScriptArgs().length > 0 && getScriptArgs()[0].equals("constlow");
        int changed = 0;
        for (MemoryBlock b : currentProgram.getMemory().getBlocks()) {
            boolean low = b.getStart().getOffset() < 0x10000000L;
            if (constLow && low && b.isInitialized() && b.isWrite() && !b.isExecute()) { b.setWrite(false); changed++; }
            println(String.format("%-24s %s-%s %s%s%s %s", b.getName(), b.getStart(), b.getEnd(),
                b.isRead() ? "r" : "-", b.isWrite() ? "w" : "-", b.isExecute() ? "x" : "-", b.isInitialized() ? "init" : "uninit"));
        }
        if (constLow) println("RFOM: " + changed + " blocks made read-only");
    }
}
