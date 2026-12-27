"""Compare state dumps (Shift+F11, src/core/state_dump.cpp) taken in two conditions.

usage: python -I dump_diff.py --good g1.bin g2.bin ... --bad b1.bin b2.bin ... [--out report.txt]

Lists 4-byte fields that are identical in every "good" dump, identical in every "bad" dump and
different between the two groups (strict), then fields that are constant in the bad dumps and
differ from every good dump (loose: the good value may vary). Records are matched by address and
size, so all dumps should come from one game session.
"""
import argparse
import mmap
import struct
import sys

import numpy as np

HEAPS = {-2: "exe .data"}


def load(path):
    f = open(path, "rb")
    mm = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
    if mm[:8] != b"RBDUMP1\0":
        sys.exit(f"{path}: not a dump")
    recs, pos = {}, 8
    while pos + 24 <= len(mm):
        addr, size, heap, caller = struct.unpack_from("<QQiI", mm, pos)
        pos += 24
        recs[(addr, size)] = (heap, caller, pos)
        pos += size
    return mm, recs


def words(mm, pos, size):
    return np.frombuffer(mm, dtype=np.uint32, count=size // 4, offset=pos)


def name(heap, caller):
    if heap in HEAPS:
        return HEAPS[heap]
    return f"heap +0x{heap:x} caller +0x{caller:x}" if heap >= 0 else f"heap ? caller +0x{caller:x}"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--good", nargs="+", required=True)
    ap.add_argument("--bad", nargs="+", required=True)
    ap.add_argument("--out")
    ap.add_argument("--max", type=int, default=4000)
    a = ap.parse_args()
    good = [load(p) for p in a.good]
    bad = [load(p) for p in a.bad]
    keys = set(good[0][1])
    for _, r in good[1:] + bad:
        keys &= set(r)
    strict, loose = [], []
    for key in sorted(keys):
        addr, size = key
        if size < 4:
            continue
        heap, caller, _ = good[0][1][key]
        g = np.stack([words(mm, r[key][2], size) for mm, r in good])
        b = np.stack([words(mm, r[key][2], size) for mm, r in bad])
        gc = np.all(g == g[0], axis=0)
        bc = np.all(b == b[0], axis=0)
        differ_all = np.all(g != b[0], axis=0)
        s = gc & bc & (g[0] != b[0])
        l = bc & differ_all & ~s
        for i in np.nonzero(s)[0]:
            strict.append((addr + 4 * i, heap, caller, 4 * i, size, [int(g[0][i])], int(b[0][i])))
        for i in np.nonzero(l)[0]:
            loose.append((addr + 4 * i, heap, caller, 4 * i, size, sorted({int(x) for x in g[:, i]}), int(b[0][i])))
    out = open(a.out, "w") if a.out else sys.stdout

    def fmt(v):
        f = struct.unpack("<f", struct.pack("<I", v))[0]
        return f"{v:08x}({f:.4g})" if 1e-6 < abs(f) < 1e7 else f"{v:08x}"

    for title, rows in (("STRICT (constant in each group, groups differ)", strict),
                        ("LOOSE (constant in bad, never equal in good)", loose)):
        print(f"== {title}: {len(rows)} fields", file=out)
        for ad, heap, caller, off, size, gv, bv in rows[: a.max]:
            print(f"{ad:016x} {name(heap, caller)} block 0x{size:x} off +0x{off:x}: good "
                  f"{','.join(fmt(x) for x in gv[:4])} bad {fmt(bv)}", file=out)
    print(f"{len(keys)} common records; strict {len(strict)}, loose {len(loose)}", file=sys.stderr)


if __name__ == "__main__":
    main()
