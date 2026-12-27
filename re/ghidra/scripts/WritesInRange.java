// Every .data address written by code in given function ranges, with its writers and readers.
// Args: out, dataLo, dataHi, codeLo1, codeHi1 [, codeLo2, codeHi2 ...] (RVAs)
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.*;
import ghidra.program.model.listing.*;
import ghidra.program.model.symbol.*;
import java.io.*;
import java.util.*;
public class WritesInRange extends GhidraScript {
  public void run() throws Exception {
    String[] a = getScriptArgs();
    long base = currentProgram.getImageBase().getOffset();
    long dlo = Long.decode(a[1]), dhi = Long.decode(a[2]);
    AddressSpace sp = currentProgram.getAddressFactory().getDefaultAddressSpace();
    ReferenceManager rm = currentProgram.getReferenceManager();
    FunctionManager fm = currentProgram.getFunctionManager();
    TreeMap<Long, TreeSet<String>> w = new TreeMap<>();
    for (int k = 3; k + 1 < a.length; k += 2) {
      AddressSet set = new AddressSet(sp.getAddress(base + Long.decode(a[k])), sp.getAddress(base + Long.decode(a[k + 1]) - 1));
      InstructionIterator it = currentProgram.getListing().getInstructions(set, true);
      while (it.hasNext()) {
        Instruction in = it.next();
        for (Reference r : in.getReferencesFrom()) {
          if (!r.getReferenceType().isWrite()) continue;
          long d = r.getToAddress().getOffset() - base;
          if (d < dlo || d >= dhi) continue;
          Function f = fm.getFunctionContaining(in.getAddress());
          w.computeIfAbsent(d, x -> new TreeSet<>()).add(f == null ? "?" : Long.toHexString(f.getEntryPoint().getOffset() - base));
        }
      }
    }
    try (PrintWriter o = new PrintWriter(a[0])) {
      for (Map.Entry<Long, TreeSet<String>> e : w.entrySet()) {
        TreeSet<String> rd = new TreeSet<>();
        for (Reference r : rm.getReferencesTo(sp.getAddress(base + e.getKey()))) {
          if (!r.getReferenceType().isRead()) continue;
          Function f = fm.getFunctionContaining(r.getFromAddress());
          rd.add(f == null ? "?" : Long.toHexString(f.getEntryPoint().getOffset() - base));
        }
        o.println(Long.toHexString(e.getKey()) + " W " + String.join(",", e.getValue()) + " R " + String.join(",", rd));
      }
    }
  }
}
