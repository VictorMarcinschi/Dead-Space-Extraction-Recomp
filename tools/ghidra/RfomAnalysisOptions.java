// Ghidra headless pre-script: turns auto-analysis options off (or sets them) before the headless
// analyzer runs, and lists the analyzers whose names match "Return" so a wrong name is visible.
//
//   analyzeHeadless <project dir> <project> -process EBOOT.elf -scriptPath tools\ghidra
//       -preScript RfomAnalysisOptions.java "Shared Return Calls" "Non-Returning Functions - Discovered"
//       [-analysisTimeoutPerFile <s>]
//
// Each argument is an option name (set to false) or "name=value". Killzone 2 (2026-11-10): with the
// recompiler's 61,326 functions seeded, those two analyzers repaired the same function bodies 35,746
// times each ("function body repair failed due to overlap", ClearFlowAndRepairCmd) for three hours.
// @category RFOM
import ghidra.app.script.GhidraScript;

import java.util.Map;

public class RfomAnalysisOptions extends GhidraScript {
    @Override
    protected void run() throws Exception {
        Map<String, String> options = getCurrentAnalysisOptionsAndValues(currentProgram);
        for (String name : options.keySet())
            if (name.contains("Return")) println("RFOM: analysis option '" + name + "' = " + options.get(name));
        for (String arg : getScriptArgs()) {
            int eq = arg.indexOf('=');
            String name = eq < 0 ? arg : arg.substring(0, eq), value = eq < 0 ? "false" : arg.substring(eq + 1);
            if (!options.containsKey(name)) { printerr("RFOM: no analysis option '" + name + "'"); continue; }
            setAnalysisOption(currentProgram, name, value);
            println("RFOM: analysis option '" + name + "' -> " + value);
        }
    }
}
