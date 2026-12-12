// Export a recomp-oriented summary of the program: functions, imports + caller counts,
// indirect calls/jumps, interesting strings.
import ghidra.app.script.GhidraScript;
import ghidra.program.model.listing.*;
import ghidra.program.model.symbol.*;
import ghidra.program.model.address.*;
import ghidra.program.model.data.*;
import java.io.*;
import java.util.*;

public class ExportSummary extends GhidraScript {
    @Override
    public void run() throws Exception {
        String outDir = getScriptArgs().length > 0 ? getScriptArgs()[0] : ".";
        Listing listing = currentProgram.getListing();
        FunctionManager fm = currentProgram.getFunctionManager();
        ReferenceManager rm = currentProgram.getReferenceManager();

        // functions
        int nFunc = 0, nThunk = 0; long totalBytes = 0;
        try (PrintWriter w = new PrintWriter(new File(outDir, "functions.tsv"))) {
            w.println("entry\tname\tsize\tthunk\tcallconv");
            for (Function f : fm.getFunctions(true)) {
                nFunc++; if (f.isThunk()) nThunk++;
                long sz = f.getBody().getNumAddresses(); totalBytes += sz;
                w.printf("%s\t%s\t%d\t%b\t%s%n", f.getEntryPoint(), f.getName(), sz, f.isThunk(), f.getCallingConventionName());
            }
        }

        // imports
        try (PrintWriter w = new PrintWriter(new File(outDir, "imports.tsv"))) {
            w.println("dll\tname\trefs");
            SymbolTable st = currentProgram.getSymbolTable();
            for (Symbol s : st.getExternalSymbols()) {
                int refs = 0;
                for (Symbol t : st.getSymbols(s.getName())) {
                    refs += t.getReferenceCount();
                }
                ExternalLocation el = currentProgram.getExternalManager().getExternalLocation(s);
                String lib = el != null ? el.getLibraryName() : "?";
                w.printf("%s\t%s\t%d%n", lib, s.getName(), refs);
            }
        }

        // indirect calls / jumps
        int indCall = 0, indJmp = 0, tableJmp = 0;
        InstructionIterator it = listing.getInstructions(true);
        while (it.hasNext()) {
            Instruction ins = it.next();
            String m = ins.getMnemonicString();
            if (!m.equals("CALL") && !m.equals("JMP")) continue;
            Object[] ops = ins.getOpObjects(0);
            boolean direct = ops.length == 1 && ops[0] instanceof Address;
            if (direct) continue;
            if (m.equals("CALL")) indCall++;
            else {
                indJmp++;
                for (Reference r : ins.getReferencesFrom())
                    if (r.getReferenceType().isComputed()) { tableJmp++; break; }
            }
        }

        // strings
        try (PrintWriter w = new PrintWriter(new File(outDir, "strings.tsv"))) {
            DataIterator di = listing.getDefinedData(true);
            while (di.hasNext()) {
                Data d = di.next();
                if (!(d.getDataType() instanceof StringDataType || d.getDataType() instanceof UnicodeDataType
                      || d.getDataType().getName().toLowerCase().contains("string"))) continue;
                Object v = d.getValue();
                if (v == null) continue;
                String s = v.toString().replace("\t", " ").replace("\n", "\\n").replace("\r", "");
                w.printf("%s\t%d\t%s%n", d.getAddress(), rm.getReferenceCountTo(d.getAddress()), s);
            }
        }

        try (PrintWriter w = new PrintWriter(new File(outDir, "summary.txt"))) {
            w.printf("functions=%d thunks=%d bytes_in_functions=%d%n", nFunc, nThunk, totalBytes);
            w.printf("indirect_calls=%d indirect_jmps=%d jmps_with_computed_refs(switch tables)=%d%n", indCall, indJmp, tableJmp);
            w.printf("image_base=%s%n", currentProgram.getImageBase());
            for (MemoryBlockSummary b : blocks()) w.println(b);
        }
    }

    record MemoryBlockSummary(String name, String start, long size, boolean exec, boolean init) {}
    List<MemoryBlockSummary> blocks() {
        List<MemoryBlockSummary> l = new ArrayList<>();
        for (var b : currentProgram.getMemory().getBlocks())
            l.add(new MemoryBlockSummary(b.getName(), b.getStart().toString(), b.getSize(), b.isExecute(), b.isInitialized()));
        return l;
    }
}
