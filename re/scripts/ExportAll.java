// Exports a whole-program view for offline searching:
//   <out>/functions.tsv  address, name, size, #callers, #callees
//   <out>/strings.tsv    string address, referencing function(s), text
//   <out>/decomp.c       decompiled C of every function in .text
//   <out>/imports.tsv    imported function -> calling functions
// Usage (headless): -postScript ExportAll.java <outdir>
// @category PoC
import java.io.*;
import java.util.*;

import ghidra.app.decompiler.*;
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.*;
import ghidra.program.model.data.StringDataInstance;
import ghidra.program.model.listing.*;
import ghidra.program.model.mem.MemoryBlock;
import ghidra.program.model.symbol.*;

public class ExportAll extends GhidraScript {

    @Override
    protected void run() throws Exception {
        File out = new File(getScriptArgs()[0]);
        out.mkdirs();
        Listing listing = currentProgram.getListing();
        FunctionManager fm = currentProgram.getFunctionManager();
        ReferenceManager rm = currentProgram.getReferenceManager();
        MemoryBlock text = currentProgram.getMemory().getBlock(".text");

        try (PrintWriter w = new PrintWriter(new File(out, "functions.tsv"), "UTF-8")) {
            for (Function f : fm.getFunctions(true)) {
                w.printf("%s\t%s\t%d\t%d\t%d%n", f.getEntryPoint(), f.getName(), f.getBody().getNumAddresses(),
                    f.getCallingFunctions(monitor).size(), f.getCalledFunctions(monitor).size());
            }
        }

        try (PrintWriter w = new PrintWriter(new File(out, "strings.tsv"), "UTF-8")) {
            for (Data d : listing.getDefinedData(true)) {
                if (!d.hasStringValue()) continue;
                StringDataInstance s = StringDataInstance.getStringDataInstance(d);
                String val = s.getStringValue();
                if (val == null) continue;
                Set<String> users = new TreeSet<>();
                for (Reference r : rm.getReferencesTo(d.getAddress())) {
                    Function f = fm.getFunctionContaining(r.getFromAddress());
                    users.add(f == null ? r.getFromAddress().toString() : f.getEntryPoint() + ":" + f.getName());
                }
                w.printf("%s\t%s\t%s%n", d.getAddress(), String.join(",", users), val.replace("\n", "\\n").replace("\t", "\\t"));
            }
        }

        try (PrintWriter w = new PrintWriter(new File(out, "imports.tsv"), "UTF-8")) {
            for (Symbol s : currentProgram.getSymbolTable().getExternalSymbols()) {
                Set<String> users = new TreeSet<>();
                for (Reference r : rm.getReferencesTo(s.getAddress())) {
                    collectUsers(r.getFromAddress(), users, fm, rm, 0);
                }
                w.printf("%s\t%s\t%s%n", s.getParentNamespace().getName(), s.getName(), String.join(",", users));
            }
        }

        DecompInterface di = new DecompInterface();
        DecompileOptions opts = new DecompileOptions();
        di.setOptions(opts);
        di.toggleCCode(true);
        di.openProgram(currentProgram);
        int n = 0;
        try (PrintWriter w = new PrintWriter(new BufferedWriter(new OutputStreamWriter(new FileOutputStream(new File(out, "decomp.c")), "UTF-8")))) {
            for (Function f : fm.getFunctions(true)) {
                if (monitor.isCancelled()) break;
                if (text != null && !text.contains(f.getEntryPoint())) continue;
                DecompileResults r = di.decompileFunction(f, 60, monitor);
                w.printf("// ==== FUNC %s %s size=%d%n", f.getEntryPoint(), f.getName(), f.getBody().getNumAddresses());
                if (r != null && r.decompileCompleted()) {
                    w.println(r.getDecompiledFunction().getC());
                } else {
                    w.println("// decompile failed: " + (r == null ? "null" : r.getErrorMessage()));
                }
                if (++n % 200 == 0) println("decompiled " + n);
            }
        }
        di.dispose();
        println("done, " + n + " functions");
    }

    // Imports are usually called through a pointer in the IAT, sometimes via a
    // jmp thunk; follow one level of thunks to the real callers.
    private void collectUsers(Address from, Set<String> users, FunctionManager fm, ReferenceManager rm, int depth) {
        Function f = fm.getFunctionContaining(from);
        if (f == null) {
            users.add(from.toString());
            return;
        }
        if (f.isThunk() && depth < 2) {
            for (Reference r : rm.getReferencesTo(f.getEntryPoint())) collectUsers(r.getFromAddress(), users, fm, rm, depth + 1);
            return;
        }
        users.add(f.getEntryPoint() + ":" + f.getName());
    }
}
