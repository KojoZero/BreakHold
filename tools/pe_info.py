"""Print basic PE info: machine, image base, sections (with entropy), imported DLLs.

Usage: python -I tools/pe_info.py <path-to-exe> [--imports-full]
Stdlib only, no pefile needed.
"""
import math
import struct
import sys


def entropy(data: bytes) -> float:
    if not data:
        return 0.0
    counts = [0] * 256
    for b in data:
        counts[b] += 1
    n = len(data)
    return -sum(c / n * math.log2(c / n) for c in counts if c)


def main(path: str, full: bool) -> None:
    with open(path, "rb") as f:
        pe = f.read()

    e_lfanew = struct.unpack_from("<I", pe, 0x3C)[0]
    machine, nsec, timestamp = struct.unpack_from("<HHI", pe, e_lfanew + 4)
    opt_size = struct.unpack_from("<H", pe, e_lfanew + 20)[0]
    opt = e_lfanew + 24
    magic = struct.unpack_from("<H", pe, opt)[0]
    is64 = magic == 0x20B
    entry = struct.unpack_from("<I", pe, opt + 16)[0]
    image_base = struct.unpack_from("<Q" if is64 else "<I", pe, opt + (24 if is64 else 28))[0]
    dd = opt + (112 if is64 else 96)
    import_rva = struct.unpack_from("<I", pe, dd + 8)[0]

    print(f"machine=0x{machine:x} {'PE32+' if is64 else 'PE32'} timestamp={timestamp}")
    print(f"image_base=0x{image_base:x} entry_rva=0x{entry:x}")

    sec_off = opt + opt_size
    sections = []
    print(f"\n{'name':<10}{'rva':>12}{'vsize':>12}{'rawsize':>12}  ent  flags")
    for i in range(nsec):
        s = sec_off + i * 40
        name = pe[s:s + 8].rstrip(b"\0").decode(errors="replace")
        vsize, rva, rawsize, rawptr = struct.unpack_from("<IIII", pe, s + 8)
        flags = struct.unpack_from("<I", pe, s + 36)[0]
        sections.append((rva, vsize, rawptr, rawsize))
        perms = ("R" if flags & 0x40000000 else "-") + ("W" if flags & 0x80000000 else "-") + ("X" if flags & 0x20000000 else "-")
        ent = entropy(pe[rawptr:rawptr + min(rawsize, 4 << 20)])
        mark = "  <- entry" if rva <= entry < rva + max(vsize, rawsize) else ""
        print(f"{name:<10}{rva:>12x}{vsize:>12x}{rawsize:>12x}  {ent:.2f} {perms}{mark}")

    def rva2off(r: int):
        for srva, vs, rp, rs in sections:
            if srva <= r < srva + max(vs, rs):
                return r - srva + rp
        return None

    print("\nimports:")
    off = rva2off(import_rva) if import_rva else None
    while off is not None:
        oft, _, _, name_rva, ft = struct.unpack_from("<IIIII", pe, off)
        if not name_rva:
            break
        noff = rva2off(name_rva)
        dll = pe[noff:pe.index(b"\0", noff)].decode()
        funcs = []
        toff = rva2off(oft or ft)
        while toff is not None:
            v = struct.unpack_from("<Q" if is64 else "<I", pe, toff)[0]
            if not v:
                break
            if v >> (63 if is64 else 31):
                funcs.append(f"#{v & 0xFFFF}")
            else:
                hoff = rva2off(v & 0x7FFFFFFF)
                funcs.append(pe[hoff + 2:pe.index(b"\0", hoff + 2)].decode())
            toff += 8 if is64 else 4
        print(f"  {dll} ({len(funcs)})" + (": " + ", ".join(funcs) if full else ""))
        off += 20


if __name__ == "__main__":
    main(sys.argv[1], "--imports-full" in sys.argv)
