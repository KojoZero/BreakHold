"""Turn a runtime image dump into a clean analysis image at the exe's preferred base.

The dump (written by the mod with [debug] dump_image=1) has every pointer relocated to that
run's ASLR base. This script:
  1. un-applies base relocations (DIR64) so pointers match the preferred ImageBase (0x140000000),
     making Ghidra addresses = 0x140000000 + RVA, the same convention as docs/notes;
  2. restores the IAT from the original exe, so imports show by name instead of as
     runtime addresses of system DLLs.

Usage: python -I tools/rebase_dump.py <dump.exe> <original game exe> <out.exe>
"""
import struct
import sys


def headers(pe: bytes):
    e = struct.unpack_from("<I", pe, 0x3C)[0]
    opt = e + 24
    nsec = struct.unpack_from("<H", pe, e + 6)[0]
    opt_size = struct.unpack_from("<H", pe, e + 20)[0]
    dd = opt + 112
    secs = []
    for i in range(nsec):
        s = opt + opt_size + i * 40
        vsize, rva, rawsize, rawptr = struct.unpack_from("<IIII", pe, s + 8)
        secs.append((pe[s:s + 8].rstrip(b"\0").decode(), rva, vsize, rawptr, rawsize))
    return opt, dd, secs


def main(dump_path: str, orig_path: str, out_path: str) -> None:
    img = bytearray(open(dump_path, "rb").read())
    orig = open(orig_path, "rb").read()

    opt, dd, _ = headers(img)
    _, odd, osecs = headers(orig)
    runtime_base = struct.unpack_from("<Q", img, opt + 24)[0]
    preferred = struct.unpack_from("<Q", orig, struct.unpack_from("<I", orig, 0x3C)[0] + 24 + 24)[0]
    delta = (runtime_base - preferred) & 0xFFFFFFFFFFFFFFFF
    print(f"runtime base 0x{runtime_base:x} -> preferred 0x{preferred:x}")

    # 1. Undo relocations. In the dump, file offset == RVA.
    reloc_rva, reloc_size = struct.unpack_from("<II", img, dd + 5 * 8)
    pos, end, fixed = reloc_rva, reloc_rva + reloc_size, 0
    while pos < end:
        page, block = struct.unpack_from("<II", img, pos)
        if block < 8:
            break
        for i in range((block - 8) // 2):
            entry = struct.unpack_from("<H", img, pos + 8 + i * 2)[0]
            kind, off = entry >> 12, entry & 0xFFF
            if kind == 10:  # IMAGE_REL_BASED_DIR64
                a = page + off
                v = struct.unpack_from("<Q", img, a)[0]
                struct.pack_into("<Q", img, a, (v - delta) & 0xFFFFFFFFFFFFFFFF)
                fixed += 1
            elif kind != 0:
                print(f"  unexpected reloc type {kind} at 0x{page + off:x}")
        pos += block
    struct.pack_into("<Q", img, opt + 24, preferred)
    print(f"un-relocated {fixed} pointers")

    # 2. Restore the IAT bytes from the original file (there they hold hint/name RVAs).
    iat_rva, iat_size = struct.unpack_from("<II", orig, odd + 12 * 8)
    for name, rva, vsize, rawptr, rawsize in osecs:
        if rva <= iat_rva < rva + max(vsize, rawsize):
            off = iat_rva - rva + rawptr
            img[iat_rva:iat_rva + iat_size] = orig[off:off + iat_size]
            print(f"restored IAT (0x{iat_size:x} bytes at RVA 0x{iat_rva:x}, from {name})")
            break

    open(out_path, "wb").write(img)
    print(f"wrote {out_path}")


if __name__ == "__main__":
    main(*sys.argv[1:4])
