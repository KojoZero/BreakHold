// Find instructions that access a field at a given offset, in functions that also reference a
// given global (typically the global holding the object pointer).
// Headless: -postScript FindFieldUse.java <out.txt> <globalRVA> <fieldOffset>
// Output: function entry, instruction RVA, instruction text (and the next instruction, which is
// usually the TEST/AND that tells you which bit is checked).
// @category PBHRollback

import java.io.PrintWriter;
import java.util.LinkedHashSet;
import java.util.Set;

import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.Function;
import ghidra.program.model.listing.Instruction;
import ghidra.program.model.scalar.Scalar;
import ghidra.program.model.symbol.Reference;

public class FindFieldUse extends GhidraScript {
	private long rva(Address a) {
		return a.getOffset() - currentProgram.getImageBase().getOffset();
	}

	@Override
	protected void run() throws Exception {
		String[] args = getScriptArgs();
		Address global = currentProgram.getImageBase().add(Long.decode(args[1]));
		long field = Long.decode(args[2]);

		Set<Function> funcs = new LinkedHashSet<>();
		for (Reference r : getReferencesTo(global)) {
			Function f = getFunctionContaining(r.getFromAddress());
			if (f != null) funcs.add(f);
		}

		int hits = 0;
		try (PrintWriter out = new PrintWriter(args[0], "UTF-8")) {
			out.printf("%d functions reference +0x%x%n", funcs.size(), Long.decode(args[1]));
			for (Function f : funcs) {
				for (Instruction ins : currentProgram.getListing().getInstructions(f.getBody(), true)) {
					boolean match = false;
					for (int op = 0; op < ins.getNumOperands() && !match; op++) {
						for (Object o : ins.getOpObjects(op)) {
							if (o instanceof Scalar && ((Scalar) o).getUnsignedValue() == field
									&& ins.getOperandRefType(op).isData() | ins.toString().contains("[")) {
								match = true;
							}
						}
					}
					if (!match || !ins.toString().contains("[")) continue;
					Instruction next = ins.getNext();
					out.printf("fn +0x%x  +0x%x  %-44s | %s%n", rva(f.getEntryPoint()), rva(ins.getAddress()), ins,
						next != null ? next.toString() : "");
					hits++;
				}
			}
		}
		println("FindFieldUse: " + funcs.size() + " functions, " + hits + " hits");
	}
}
