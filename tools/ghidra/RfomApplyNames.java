// Ghidra headless script: applies tools/ghidra/names_BCES00001.txt to the project — renames
// functions ("f"), adds data labels ("d"), and puts the "; comment" part on the address as a
// plate comment (functions) or EOL comment (data). Re-running replaces our earlier names.
//   analyzeHeadless <dir> <project> -process game.elf -noanalysis
//       -scriptPath tools\ghidra -postScript RfomApplyNames.java <names file>
// @category RFOM
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.CodeUnit;
import ghidra.program.model.listing.Function;
import ghidra.program.model.symbol.SourceType;
import ghidra.program.model.symbol.Symbol;

import java.nio.file.Files;
import java.nio.file.Paths;

public class RfomApplyNames extends GhidraScript {
    @Override
    protected void run() throws Exception {
        int fn = 0, data = 0, bad = 0;
        for (String line : Files.readAllLines(Paths.get(getScriptArgs()[0]))) {
            line = line.trim();
            if (line.isEmpty() || line.startsWith("#")) continue;
            String comment = null;
            int semi = line.indexOf(';');
            if (semi >= 0) { comment = line.substring(semi + 1).trim(); line = line.substring(0, semi).trim(); }
            String[] p = line.split("\\s+");
            if (p.length < 3) { println("RFOM: bad line " + line); bad++; continue; }
            Address a = toAddr(Long.parseLong(p[0], 16));
            if (p[1].equals("f")) {
                Function f = getFunctionAt(a);
                if (f == null) { println("RFOM: no function at " + a); bad++; continue; }
                f.setName(p[2], SourceType.USER_DEFINED);
                if (comment != null) f.setComment(comment);
                fn++;
            } else {
                Symbol s = getSymbolAt(a);
                if (s == null || !s.getName().equals(p[2])) createLabel(a, p[2], true, SourceType.USER_DEFINED);
                if (comment != null) setEOLComment(a, comment);
                data++;
            }
        }
        println("RFOM: " + fn + " functions, " + data + " labels, " + bad + " problems");
    }
}
