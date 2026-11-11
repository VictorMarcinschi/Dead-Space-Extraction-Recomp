// Ghidra headless script: in the read-only data blocks below 0x10000000 (TOC + pointer tables),
// types every aligned 32-bit word whose value is a mapped address as a pointer, so the decompiler
// follows TOC -> table -> global / string chains and shows the targets.
//
//   analyzeHeadless <dir> <project> -process game.elf -noanalysis
//       -scriptPath tools\ghidra -postScript RfomTypePointers.java
// @category RFOM
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.data.Pointer32DataType;
import ghidra.program.model.listing.Data;
import ghidra.program.model.mem.Memory;
import ghidra.program.model.mem.MemoryBlock;

public class RfomTypePointers extends GhidraScript {
    @Override
    protected void run() throws Exception {
        Memory mem = currentProgram.getMemory();
        int typed = 0, skipped = 0;
        for (MemoryBlock b : mem.getBlocks()) {
            long start = b.getStart().getOffset();
            if (start >= 0x10000000L || start < 0x00670000L || !b.isInitialized() || b.isExecute() || b.isWrite()) continue;
            for (Address a = b.getStart(); a.compareTo(b.getEnd()) < 0; a = a.add(4)) {
                monitor.checkCancelled();
                if ((a.getOffset() & 3) != 0) continue;
                int v = mem.getInt(a);
                long uv = v & 0xFFFFFFFFL;
                if (uv < 0x10000) continue;
                Address t = toAddr(uv);
                if (!mem.contains(t)) continue;
                Data d = getDataAt(a);
                if (d != null && d.isPointer()) continue;
                try {
                    clearListing(a, a.add(3));
                    createData(a, Pointer32DataType.dataType);
                    typed++;
                } catch (Exception e) { skipped++; }
            }
        }
        println("RFOM: " + typed + " pointers typed, " + skipped + " skipped");
    }
}
