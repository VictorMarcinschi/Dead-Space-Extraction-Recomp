// Ghidra headless script: seeds a PS3 game.elf / EBOOT.elf program with the function list our
// recompiler found (Ghidra does not follow the PS3 function descriptor table, so its own analysis
// finds only a fraction of the code), names them sub_XXXXXXXX like the generated C++, sets r2 to
// the TOC base on every function so TOC-relative loads resolve, then re-runs auto-analysis.
//
//   analyzeHeadless <project dir> <project> -process game.elf -noanalysis
//       -scriptPath tools\ghidra -postScript RfomImportFunctions.java <function list> <toc hex> [noanalyze]
//
// <function list>: one hex address per line (e.g. from generated_game/ppu_table.cpp), optionally
// followed by that function's TOC ("addr toc", as rfom-recomp --write-funcs writes it): executables
// with several TOCs (Heavenly Sword: six) need r2 per function; <toc hex> is the default.
// @category RFOM
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.address.AddressSet;
import ghidra.program.model.lang.Register;
import ghidra.program.model.listing.Function;
import ghidra.program.model.symbol.SourceType;

import java.math.BigInteger;
import java.nio.file.Files;
import java.nio.file.Paths;
import java.util.List;

public class RfomImportFunctions extends GhidraScript {
    @Override
    protected void run() throws Exception {
        String[] args = getScriptArgs();
        if (args.length < 2) {
            printerr("usage: RfomImportFunctions.java <function list> <toc hex>");
            return;
        }
        List<String> lines = Files.readAllLines(Paths.get(args[0]));
        BigInteger toc = new BigInteger(args[1].replaceFirst("^0[xX]", ""), 16);
        Register r2 = currentProgram.getRegister("r2");
        int created = 0, named = 0, existing = 0, failed = 0;
        monitor.initialize(lines.size());
        for (String line : lines) {
            monitor.checkCancelled();
            monitor.incrementProgress(1);
            String s = line.trim();
            if (s.isEmpty() || s.startsWith("#")) continue;
            String[] cols = s.split("\\s+");
            Address a = toAddr(Long.parseLong(cols[0], 16));
            BigInteger ftoc = cols.length > 1 ? new BigInteger(cols[1], 16) : toc;
            // r2 = TOC from the entry on (the analyzer propagates it through the function)
            currentProgram.getProgramContext().setValue(r2, a, a, ftoc);
            Function f = getFunctionAt(a);
            if (f == null) {
                disassemble(a);
                f = createFunction(a, null);
                if (f == null) { failed++; continue; }
                created++;
            } else existing++;
            if (f.getSymbol().getSource() == SourceType.DEFAULT) {
                f.setName(String.format("sub_%08X", a.getOffset()), SourceType.IMPORTED);
                named++;
            }
        }
        println(String.format("RFOM: %d functions created, %d already present, %d named, %d failed", created, existing, named, failed));
        // "noanalyze" (third argument): seed only; analyse in a second headless -process run, where
        // RfomAnalysisOptions.java can turn analyzers off first (Killzone 2's repair loop) and
        // -analysisTimeoutPerFile bounds it, with the seeded project already saved.
        if (args.length > 2 && args[2].equalsIgnoreCase("noanalyze")) return;
        analyzeAll(currentProgram);
        println(String.format("RFOM: %d functions after analysis", currentProgram.getFunctionManager().getFunctionCount()));
    }
}
