// List indirect CALL/JMP instructions through [reg + offset] (a vtable slot) within an RVA range.
// Headless: -postScript FindCallSlot.java <out.txt> <loRVA> <hiRVA> <offset> [<loRVA> <hiRVA> ...]
// Output: containing function entry, instruction RVA, instruction text.
// @category PBHRollback

import java.io.PrintWriter;

import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.lang.Register;
import ghidra.program.model.listing.Function;
import ghidra.program.model.listing.Instruction;
import ghidra.program.model.listing.InstructionIterator;
import ghidra.program.model.scalar.Scalar;

public class FindCallSlot extends GhidraScript {
	private long rva(Address a) {
		return a.getOffset() - currentProgram.getImageBase().getOffset();
	}

	@Override
	protected void run() throws Exception {
		String[] args = getScriptArgs();
		if (args.length < 4) {
			printerr("usage: FindCallSlot <out.txt> <loRVA> <hiRVA> <offset> [<loRVA> <hiRVA> ...]");
			return;
		}
		long off = Long.decode(args[3]);
		Address base = currentProgram.getImageBase();
		try (PrintWriter out = new PrintWriter(args[0], "UTF-8")) {
			for (int r = 1; r + 1 < args.length; r += (r == 1 ? 3 : 2)) {
				long lo = Long.decode(args[r]), hi = Long.decode(args[r + 1]);
				out.printf("---- +0x%x .. +0x%x, slot +0x%x ----%n", lo, hi, off);
				InstructionIterator it = currentProgram.getListing().getInstructions(base.add(lo), true);
				while (it.hasNext() && !monitor.isCancelled()) {
					Instruction ins = it.next();
					if (rva(ins.getAddress()) >= hi) break;
					String m = ins.getMnemonicString();
					if (!m.equals("CALL") && !m.equals("JMP")) continue;
					Object[] ops = ins.getOpObjects(0);
					boolean hasReg = false, hasOff = false;
					for (Object o : ops) {
						if (o instanceof Register) hasReg = true;
						if (o instanceof Scalar && ((Scalar) o).getUnsignedValue() == off) hasOff = true;
					}
					if (!hasReg || !hasOff || !ins.toString().contains("[")) continue;
					Function f = getFunctionContaining(ins.getAddress());
					out.printf("fn %s  +0x%x  %s%n", f == null ? "?" : String.format("+0x%x", rva(f.getEntryPoint())),
							rva(ins.getAddress()), ins);
				}
			}
		}
	}
}
