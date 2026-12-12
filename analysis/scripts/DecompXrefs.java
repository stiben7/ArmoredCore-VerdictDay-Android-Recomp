// Args: outFile addr1 [addr2 ...]
// For each address: if it is data, decompile every function that references it;
// if it is inside a function, decompile that function.
import ghidra.app.script.GhidraScript;
import ghidra.app.decompiler.*;
import ghidra.program.model.listing.*;
import ghidra.program.model.symbol.*;
import ghidra.program.model.address.*;
import java.io.*;
import java.util.*;

public class DecompXrefs extends GhidraScript {
    @Override
    public void run() throws Exception {
        String[] a = getScriptArgs();
        DecompInterface di = new DecompInterface();
        di.openProgram(currentProgram);
        FunctionManager fm = currentProgram.getFunctionManager();
        Set<Function> done = new LinkedHashSet<>();
        try (PrintWriter w = new PrintWriter(new File(a[0]))) {
            for (int i = 1; i < a.length; i++) {
                Address addr = toAddr(a[i]);
                List<Function> fs = new ArrayList<>();
                Function f = fm.getFunctionContaining(addr);
                if (f != null) fs.add(f);
                else for (Reference r : getReferencesTo(addr)) {
                    Function g = fm.getFunctionContaining(r.getFromAddress());
                    if (g != null) fs.add(g);
                    else w.printf("// ref from %s (no function)%n", r.getFromAddress());
                }
                w.printf("//==== %s ====%n", addr);
                for (Function g : fs) {
                    if (!done.add(g)) { w.printf("// (already printed %s)%n", g.getName()); continue; }
                    DecompileResults res = di.decompileFunction(g, 60, monitor);
                    w.printf("// ---- %s @ %s%n", g.getName(), g.getEntryPoint());
                    w.println(res.decompileCompleted() ? res.getDecompiledFunction().getC() : "// decompile failed: " + res.getErrorMessage());
                }
            }
        }
    }
}
