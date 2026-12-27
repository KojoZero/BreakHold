// List every instruction referencing an address (RVA), grouped by containing function.
// Headless: -postScript XrefsTo.java <out.txt> <rva> [<rva> ...]
// @category PBHRollback

import java.io.PrintWriter;

import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.Function;
import ghidra.program.model.listing.Instruction;
import ghidra.program.model.symbol.Reference;

public class XrefsTo extends GhidraScript {
	private long rva(Address a) {
		return a.getOffset() - currentProgram.getImageBase().getOffset();
	}

	@Override
	protected void run() throws Exception {
		String[] args = getScriptArgs();
		Address base = currentProgram.getImageBase();
		try (PrintWriter out = new PrintWriter(args[0], "UTF-8")) {
			for (int i = 1; i < args.length; i++) {
				Address target = base.add(Long.decode(args[i]));
				out.printf("==== refs to +0x%x ====%n", Long.decode(args[i]));
				for (Reference r : getReferencesTo(target)) {
					Instruction ins = getInstructionAt(r.getFromAddress());
					Function f = getFunctionContaining(r.getFromAddress());
					out.printf("  fn %-12s +0x%x  %-6s %s%n",
						f != null ? String.format("+0x%x", rva(f.getEntryPoint())) : "?",
						rva(r.getFromAddress()), r.getReferenceType().isWrite() ? "WRITE" : "read",
						ins != null ? ins.toString() : "");
				}
			}
		}
	}
}
