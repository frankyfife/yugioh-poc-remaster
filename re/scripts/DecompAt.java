// Decompiles the functions containing the given addresses into <out>.
// Creates a function first if none exists there.
// Usage (headless): -postScript DecompAt.java <outfile> <addr> [<addr> ...]
// @category PoC
import java.io.*;

import ghidra.app.cmd.function.CreateFunctionCmd;
import ghidra.app.decompiler.*;
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.Function;

public class DecompAt extends GhidraScript {
    @Override
    protected void run() throws Exception {
        String[] args = getScriptArgs();
        DecompInterface di = new DecompInterface();
        di.toggleCCode(true);
        di.openProgram(currentProgram);
        try (PrintWriter w = new PrintWriter(new File(args[0]), "UTF-8")) {
            for (int i = 1; i < args.length; i++) {
                Address a = toAddr(args[i]);
                Function f = getFunctionContaining(a);
                if (f == null) {
                    disassemble(a);
                    new CreateFunctionCmd(a).applyTo(currentProgram);
                    f = getFunctionAt(a);
                }
                if (f == null) {
                    w.println("// no function at " + a);
                    continue;
                }
                DecompileResults r = di.decompileFunction(f, 120, monitor);
                w.printf("// ==== FUNC %s %s size=%d%n", f.getEntryPoint(), f.getName(), f.getBody().getNumAddresses());
                w.println(r.decompileCompleted() ? r.getDecompiledFunction().getC() : "// failed: " + r.getErrorMessage());
            }
        }
        di.dispose();
    }
}
