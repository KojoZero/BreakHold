// List defined strings matching a regex (case-insensitive), with the functions that reference them.
// Headless: -postScript FindStrings.java <out.txt> <regex> [<max refs per string>]
// @category PBHRollback

import java.io.PrintWriter;
import java.util.regex.Pattern;

import ghidra.app.script.GhidraScript;
import ghidra.program.model.listing.Data;
import ghidra.program.model.listing.DataIterator;
import ghidra.program.model.listing.Function;
import ghidra.program.model.symbol.Reference;

public class FindStrings extends GhidraScript {
	@Override
	protected void run() throws Exception {
		String[] args = getScriptArgs();
		Pattern p = Pattern.compile(args[1], Pattern.CASE_INSENSITIVE);
		int maxRefs = args.length > 2 ? Integer.parseInt(args[2]) : 8;
		long base = currentProgram.getImageBase().getOffset();
		try (PrintWriter out = new PrintWriter(args[0], "UTF-8")) {
			DataIterator it = currentProgram.getListing().getDefinedData(true);
			while (it.hasNext() && !monitor.isCancelled()) {
				Data d = it.next();
				if (!d.hasStringValue()) continue;
				Object v = d.getValue();
				if (v == null) continue;
				String s = v.toString();
				if (!p.matcher(s).find()) continue;
				out.printf("+0x%x  \"%s\"%n", d.getAddress().getOffset() - base, s.replace("\n", "\\n"));
				int n = 0;
				for (Reference r : getReferencesTo(d.getAddress())) {
					if (n++ >= maxRefs) { out.println("    ..."); break; }
					Function f = getFunctionContaining(r.getFromAddress());
					out.printf("    ref +0x%x  in %s%n", r.getFromAddress().getOffset() - base,
							f == null ? "?" : String.format("%s +0x%x", f.getName(), f.getEntryPoint().getOffset() - base));
				}
			}
		}
	}
}
