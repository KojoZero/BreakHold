// For each RVA given, find the containing function and print: entry RVA, size, callers,
// callees (with the call-site RVA), and the decompiled C. Output goes to a text file.
//
// Headless usage (after analysis):
//   analyzeHeadless.bat <projdir> DOA6LR -process <program> -noanalysis -readOnly
//     -scriptPath re/ghidra/scripts -postScript DecompileAt.java <out.txt> 0x926344 0x373652a ...
//
// RVAs are relative to the image base (0x140000000), matching docs/notes.
// @category PBHRollback

import java.io.PrintWriter;
import java.util.LinkedHashSet;
import java.util.Set;

import ghidra.app.decompiler.DecompInterface;
import ghidra.app.decompiler.DecompileResults;
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.Function;
import ghidra.program.model.listing.Instruction;
import ghidra.program.model.symbol.Reference;

public class DecompileAt extends GhidraScript {
	private long rva(Address a) {
		return a.getOffset() - currentProgram.getImageBase().getOffset();
	}

	@Override
	protected void run() throws Exception {
		String[] args = getScriptArgs();
		if (args.length < 2) {
			printerr("usage: DecompileAt <out.txt> <rva> [rva...]");
			return;
		}
		DecompInterface decomp = new DecompInterface();
		decomp.openProgram(currentProgram);
		Address base = currentProgram.getImageBase();

		try (PrintWriter out = new PrintWriter(args[0], "UTF-8")) {
			Set<Function> done = new LinkedHashSet<>();
			for (int i = 1; i < args.length; i++) {
				long off = Long.decode(args[i]);
				Address addr = base.add(off);
				// A return address points just past the call: look one byte back for the containing function.
				Function f = getFunctionContaining(addr);
				if (f == null) f = getFunctionContaining(addr.subtract(1));
				out.printf("==================== query +0x%x ====================%n", off);
				if (f == null) {
					out.println("  no function contains this address");
					continue;
				}
				out.printf("function %s  entry +0x%x  size 0x%x%n", f.getName(), rva(f.getEntryPoint()),
					f.getBody().getNumAddresses());
				if (!done.add(f)) {
					out.println("  (already printed above)");
					continue;
				}

				out.println("callers:");
				for (Function c : f.getCallingFunctions(monitor))
					out.printf("  %s +0x%x%n", c.getName(), rva(c.getEntryPoint()));

				out.println("calls (site -> target):");
				for (Instruction ins : currentProgram.getListing().getInstructions(f.getBody(), true)) {
					if (!ins.getFlowType().isCall()) continue;
					String target = "indirect";
					for (Reference r : ins.getReferencesFrom()) {
						if (!r.getReferenceType().isCall()) continue;
						Function t = getFunctionAt(r.getToAddress());
						target = (t != null ? t.getName() + " " : "") + String.format("+0x%x", rva(r.getToAddress()));
					}
					out.printf("  +0x%x -> %s    %s%n", rva(ins.getAddress()), target, ins);
				}

				DecompileResults res = decomp.decompileFunction(f, 120, monitor);
				out.println("decompiled:");
				out.println(res.decompileCompleted() ? res.getDecompiledFunction().getC() : "  (failed: " + res.getErrorMessage() + ")");
			}
		}
		decomp.dispose();
	}
}
