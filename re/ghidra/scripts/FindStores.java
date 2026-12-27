// List instructions that write a memory operand at [reg + offset] within an RVA range.
// Headless: -postScript FindStores.java <out.txt> <loRVA> <hiRVA> <offset>
// Output: containing function entry, instruction RVA, instruction text.
// @category PBHRollback

import java.io.PrintWriter;

import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.Function;
import ghidra.program.model.listing.Instruction;
import ghidra.program.model.listing.InstructionIterator;

public class FindStores extends GhidraScript {
	@Override
	protected void run() throws Exception {
		String[] args = getScriptArgs();
		Address base = currentProgram.getImageBase();
		Address lo = base.add(Long.decode(args[1]));
		Address hi = base.add(Long.decode(args[2]));
		String needle = String.format("+ 0x%x]", Long.decode(args[3]));
		try (PrintWriter out = new PrintWriter(args[0], "UTF-8")) {
			InstructionIterator it = currentProgram.getListing().getInstructions(lo, true);
			while (it.hasNext() && !monitor.isCancelled()) {
				Instruction ins = it.next();
				if (ins.getAddress().compareTo(hi) > 0) break;
				if (ins.getNumOperands() < 1) continue;
				String op0 = ins.getDefaultOperandRepresentation(0);
				if (!op0.contains(needle)) continue;
				String m = ins.getMnemonicString();
				if (m.equals("CMP") || m.startsWith("TEST") || m.startsWith("PREFETCH")) continue;
				Function f = getFunctionContaining(ins.getAddress());
				long fe = f == null ? 0 : f.getEntryPoint().getOffset() - base.getOffset();
				out.printf("fn +0x%x  +0x%x  %s%n", fe, ins.getAddress().getOffset() - base.getOffset(), ins);
			}
		}
	}
}
