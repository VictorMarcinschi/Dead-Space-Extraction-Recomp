// Ghidra headless script: strings matching a regex (case-insensitive) and the functions that use
// them, directly or through a pointer (PS3 code loads string addresses from the TOC / data
// pointers). Output contains game strings: keep it in gamedata/.
//
//   analyzeHeadless <dir> <project> -process game.elf -noanalysis -readOnly
//       -scriptPath tools\ghidra -postScript RfomStringRefs.java <out file> <regex>
// @category RFOM
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.Data;
import ghidra.program.model.listing.DataIterator;
import ghidra.program.model.listing.Function;
import ghidra.program.model.mem.Memory;
import ghidra.program.model.mem.MemoryBlock;
import ghidra.program.model.symbol.Reference;

import java.io.PrintWriter;
import java.util.TreeSet;
import java.util.regex.Pattern;

public class RfomStringRefs extends GhidraScript {
    void users(Address target, TreeSet<String> out, int depth) {
        for (Reference r : getReferencesTo(target)) {
            Function f = getFunctionContaining(r.getFromAddress());
            if (f != null) out.add(f.getName() + "@" + f.getEntryPoint());
            else if (depth > 0) users(r.getFromAddress(), out, depth - 1);  // pointer in data
        }
    }

    @Override
    protected void run() throws Exception {
        String[] args = getScriptArgs();
        // @<file>: regex read from a file (analyzeHeadless.bat runs through cmd, which mangles | and ())
        String re = args[1].startsWith("@") ? new String(java.nio.file.Files.readAllBytes(java.nio.file.Paths.get(args[1].substring(1))), "UTF-8").trim() : args[1];
        Pattern p = Pattern.compile(re, Pattern.CASE_INSENSITIVE);
        Memory mem = currentProgram.getMemory();
        try (PrintWriter out = new PrintWriter(args[0], "UTF-8")) {
            DataIterator it = currentProgram.getListing().getDefinedData(true);
            int n = 0;
            while (it.hasNext() && !monitor.isCancelled()) {
                Data d = it.next();
                if (!d.hasStringValue()) continue;
                String s = String.valueOf(d.getValue());
                if (!p.matcher(s).find()) continue;
                TreeSet<String> fs = new TreeSet<>();
                users(d.getAddress(), fs, 2);
                // pointers to the string anywhere in initialized memory (TOC entries, tables)
                long v = d.getAddress().getOffset();
                byte[] pat = { (byte) (v >> 24), (byte) (v >> 16), (byte) (v >> 8), (byte) v };
                for (MemoryBlock b : mem.getBlocks()) {
                    if (!b.isInitialized()) continue;
                    Address a = b.getStart();
                    while (a != null && a.compareTo(b.getEnd()) <= 0) {
                        a = mem.findBytes(a, b.getEnd(), pat, null, true, monitor);
                        if (a == null) break;
                        if ((a.getOffset() & 3) == 0) users(a, fs, 2);
                        a = a.add(4);
                    }
                }
                out.println(d.getAddress() + "  \"" + s.replace("\n", "\\n") + "\"  <- " + fs);
                n++;
            }
            println("RFOM: " + n + " strings");
        }
    }
}
