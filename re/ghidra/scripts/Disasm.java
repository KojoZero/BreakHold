// Print `count` instructions starting at an RVA, with resolved references (strings, functions).
// Headless: -postScript Disasm.java <out.txt> <rva> <count> [<rva> <count> ...]
// @category PBHRollback

import java.io.PrintWriter;

import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.Data;
import ghidra.program.model.listing.Function;
import ghidra.program.model.listing.Instruction;
import ghidra.program.model.symbol.Reference;

public class Disasm extends GhidraScript {
	private long rva(Address a) {
		return a.getOffset() - currentProgram.getImageBase().getOffset();
	}

	@Override
	protected void run() throws Exception {
		String[] args = getScriptArgs();
		Address base = currentProgram.getImageBase();
		try (PrintWriter out = new PrintWriter(args[0], "UTF-8")) {
			for (int a = 1; a + 1 < args.length; a += 2) {
				Instruction ins = getInstructionContaining(base.add(Long.decode(args[a])));
				int count = Integer.parseInt(args[a + 1]);
				out.printf("---- +0x%x ----%n", Long.decode(args[a]));
				for (int i = 0; i < count && ins != null; i++, ins = ins.getNext()) {
					StringBuilder note = new StringBuilder();
					for (Reference r : ins.getReferencesFrom()) {
						Data d = getDataAt(r.getToAddress());
						Function f = getFunctionAt(r.getToAddress());
						if (d != null && d.hasStringValue()) note.append(" \"").append(d.getValue()).append('"');
						else if (f != null) note.append(String.format(" fn+0x%x", rva(f.getEntryPoint())));
						else note.append(String.format(" @+0x%x", rva(r.getToAddress())));
					}
					out.printf("  +0x%x  %-48s%s%n", rva(ins.getAddress()), ins, note);
				}
			}
		}
	}
}
