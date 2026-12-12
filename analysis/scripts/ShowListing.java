// Print code units and owning functions in a range. Args: start end
import ghidra.app.script.GhidraScript;
import ghidra.program.model.listing.*;
import ghidra.program.model.address.*;
public class ShowListing extends GhidraScript {
    public void run() throws Exception {
        String[] a = getScriptArgs();
        Address s = toAddr(a[0]), e = toAddr(a[1]);
        Listing l = currentProgram.getListing();
        for (CodeUnit cu : l.getCodeUnits(new AddressSet(s, e), true)) {
            Function f = currentProgram.getFunctionManager().getFunctionContaining(cu.getMinAddress());
            println(cu.getMinAddress() + " len " + cu.getLength() + " " + cu + (f != null ? "   [in " + f.getName() + " @ " + f.getEntryPoint() + "]" : ""));
        }
    }
}
