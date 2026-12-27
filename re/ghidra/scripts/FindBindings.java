// Map script-binding names to native functions.
// For every defined string matching a regex, find code that references it, then look at the
// nearby instructions for a reference to a function entry: the `lea r9, func` /
// `lea r8, "name"` pattern used when natives are registered with the script VM.
//
// Headless: -postScript FindBindings.java <out.txt> <regex | @file-with-regex>
// (use @file on Windows: analyzeHeadless.bat is a batch file and cmd.exe treats | as a pipe)
// Output lines: name <TAB> bound function RVA <TAB> registering site RVA
// @category PBHRollback

import java.io.PrintWriter;
import java.util.regex.Pattern;

import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.Data;
import ghidra.program.model.listing.Function;
import ghidra.program.model.listing.Instruction;
import ghidra.program.model.symbol.Reference;

public class FindBindings extends GhidraScript {
	private static final int WINDOW = 8;

	private long rva(Address a) {
		return a.getOffset() - currentProgram.getImageBase().getOffset();
	}

	private String scan(Instruction cur, boolean forward) {
		for (int i = 0; i < WINDOW && cur != null; i++) {
			for (Reference r : cur.getReferencesFrom()) {
				Data d = getDataAt(r.getToAddress());
				if (d != null && d.hasStringValue()) return null; // hit the neighbouring entry's name: stop
				Function f = getFunctionAt(r.getToAddress());
				if (f != null && !r.getReferenceType().isCall() && !r.getReferenceType().isJump())
					return String.format("+0x%x", rva(f.getEntryPoint()));
			}
			cur = forward ? cur.getNext() : cur.getPrevious();
		}
		return null;
	}

	@Override
	protected void run() throws Exception {
		String[] args = getScriptArgs();
		String re = args.length > 1 ? args[1] : "^(battle|kids::module)::";
		if (re.startsWith("@")) re = new String(java.nio.file.Files.readAllBytes(java.nio.file.Paths.get(re.substring(1))), "UTF-8").trim();
		Pattern pat = Pattern.compile(re);
		int strings = 0, bound = 0;
		try (PrintWriter out = new PrintWriter(args[0], "UTF-8")) {
			for (Data d : currentProgram.getListing().getDefinedData(true)) {
				if (monitor.isCancelled()) break;
				if (!d.hasStringValue()) continue;
				String s = String.valueOf(d.getValue());
				if (!pat.matcher(s).find()) continue;
				strings++;
				boolean any = false;
				for (Reference ref : getReferencesTo(d.getAddress())) {
					Instruction ins = getInstructionAt(ref.getFromAddress());
					if (ins == null) continue;
					Function site = getFunctionContaining(ins.getAddress());
					// The game registers as `lea r9, func; lea r8, "name"`: the function comes BEFORE the name.
					// Search backward first, then forward as a fallback for other registration styles.
					String found = scan(ins.getPrevious(), false);
					if (found == null) found = scan(ins.getNext(), true);
					out.printf("%s\t%s\t+0x%x\t%s%n", s, found != null ? found : "-", rva(ins.getAddress()),
						site != null ? String.format("in +0x%x", rva(site.getEntryPoint())) : "");
					any = true;
					if (found != null) bound++;
				}
				if (!any) out.printf("%s\t-\t(no code refs)%n", s);
			}
		}
		println(String.format("FindBindings: %d strings, %d bound", strings, bound));
	}
}
