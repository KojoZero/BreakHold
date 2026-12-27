// Print raw bytes at RVAs (for byte signatures).
// Headless: -postScript Bytes.java <out.txt> <rva> <count> [<rva> <count> ...]
// @category PBHRollback

import java.io.PrintWriter;

import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;

public class Bytes extends GhidraScript {
	@Override
	protected void run() throws Exception {
		String[] args = getScriptArgs();
		Address base = currentProgram.getImageBase();
		try (PrintWriter out = new PrintWriter(args[0], "UTF-8")) {
			for (int a = 1; a + 1 < args.length; a += 2) {
				long rva = Long.decode(args[a]);
				int n = Integer.parseInt(args[a + 1]);
				byte[] b = getBytes(base.add(rva), n);
				StringBuilder sb = new StringBuilder();
				for (byte x : b) sb.append(String.format("%02X ", x & 0xff));
				out.printf("+0x%x  %s%n", rva, sb.toString().trim());
			}
		}
	}
}
