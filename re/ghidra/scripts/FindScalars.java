// List instructions with a given immediate/scalar operand (e.g. RNG constants), grouped by function.
// Headless: -postScript FindScalars.java <out.txt> <value> [<value> ...]   (values as 0x... ; matched as 32 and 64 bit)
// @category PBHRollback

import java.io.PrintWriter;
import java.util.HashSet;
import java.util.Set;

import ghidra.app.script.GhidraScript;
import ghidra.program.model.listing.Function;
import ghidra.program.model.listing.Instruction;
import ghidra.program.model.listing.InstructionIterator;
import ghidra.program.model.scalar.Scalar;

public class FindScalars extends GhidraScript {
	@Override
	protected void run() throws Exception {
		String[] args = getScriptArgs();
		Set<Long> want = new HashSet<>();
		for (int i = 1; i < args.length; i++) want.add(Long.parseUnsignedLong(args[i].replace("0x", ""), 16));
		long base = currentProgram.getImageBase().getOffset();
		try (PrintWriter out = new PrintWriter(args[0], "UTF-8")) {
			InstructionIterator it = currentProgram.getListing().getInstructions(true);
			while (it.hasNext() && !monitor.isCancelled()) {
				Instruction ins = it.next();
				for (int op = 0; op < ins.getNumOperands(); op++) {
					for (Object o : ins.getOpObjects(op)) {
						if (!(o instanceof Scalar)) continue;
						Scalar s = (Scalar) o;
						long v = s.getUnsignedValue();
						long v32 = v & 0xffffffffL;
						if (want.contains(v) || want.contains(v32)) {
							Function f = getFunctionContaining(ins.getAddress());
							out.printf("0x%x  fn %s  +0x%x  %s%n", v, f != null ? String.format("+0x%x", f.getEntryPoint().getOffset() - base) : "?",
								ins.getAddress().getOffset() - base, ins.toString());
						}
					}
				}
			}
		}
	}
}
