#!/usr/bin/env python3
"""
scripts/gen_bad_modules.py — build crafted ELF32 objects that exercise the
loader's bounds checks (v38.175).

Each fixture is a hello.o patched in one field, so the loader's defensive
path is tested on objects that are VALID at the header level and hostile in a
table:

  hugebss.o    a section retyped to SHT_NOBITS|SHF_ALLOC with sh_size
               0xFFFFFFFD — a 32-bit (sh_size + 3) & ~3 wraps to 0, so a
               trusting loader counts 0 bytes, kmallocs a small block and
               then memsets ~4 GB.
  badreloc.o   the first R_386_32 record's r_offset set to 0xFFFFFFFC —
               r_offset + 4 wraps to 0, passes any size check, and the patch
               lands 4 bytes BEFORE the section block.
  truncelf.o   hello.o cut to 64 bytes — magic passes, the section header
               table does not fit.

Usage: python3 scripts/gen_bad_modules.py <in.o> <outdir>
"""
import os
import struct
import sys

EI_CLASS, EI_DATA = 4, 5
SHT_NOBITS = 8
SHT_REL = 9
SHF_ALLOC = 0x2
R_386_32 = 1


def shdrs(buf):
    e_shoff, = struct.unpack_from("<I", buf, 0x20)
    e_shentsize, e_shnum = struct.unpack_from("<HH", buf, 0x2E)
    out = []
    for i in range(e_shnum):
        off = e_shoff + i * e_shentsize
        fields = struct.unpack_from("<10I", buf, off)
        out.append({"off": off, "fields": list(fields)})
    return out


def emit_hugebss(buf):
    b = bytearray(buf)
    for s in shdrs(b):
        f = s["fields"]
        sh_type, sh_flags, sh_size = f[1], f[2], f[5]
        if sh_type != SHT_NOBITS and sh_type != 0 and sh_size > 0:
            # retype the LAST such section to huge NOBITS|ALLOC
            pass
    # Pick the last non-empty non-NOBITS section and retype it.
    target = None
    for s in shdrs(b):
        f = s["fields"]
        if f[1] not in (0, SHT_NOBITS) and f[5] > 0:
            target = s
    if target is None:
        raise SystemExit("hugebss: no suitable section")
    off = target["off"]
    struct.pack_into("<I", b, off + 4, SHT_NOBITS)          # sh_type
    struct.pack_into("<I", b, off + 8, SHF_ALLOC)           # sh_flags
    struct.pack_into("<I", b, off + 20, 0xFFFFFFFD)         # sh_size
    return bytes(b)


def emit_badreloc(buf):
    b = bytearray(buf)
    for s in shdrs(b):
        f = s["fields"]
        if f[1] != SHT_REL:
            continue
        rel_off, rel_size = f[4], f[5]
        n = rel_size // 8
        for r in range(n):
            rec = rel_off + r * 8
            r_offset, r_info = struct.unpack_from("<II", b, rec)
            if (r_info & 0xFF) == R_386_32:
                struct.pack_into("<I", b, rec, 0xFFFFFFFC)
                return bytes(b)
    raise SystemExit("badreloc: no R_386_32 record")


def main():
    if len(sys.argv) != 3:
        print(__doc__)
        return 2
    src, outdir = sys.argv[1], sys.argv[2]
    os.makedirs(outdir, exist_ok=True)
    buf = open(src, "rb").read()
    open(os.path.join(outdir, "hugebss.o"), "wb").write(emit_hugebss(buf))
    open(os.path.join(outdir, "badreloc.o"), "wb").write(emit_badreloc(buf))
    open(os.path.join(outdir, "truncelf.o"), "wb").write(buf[:64])
    print(f"[gen_bad_modules] {outdir}: hugebss.o badreloc.o truncelf.o")
    return 0


if __name__ == "__main__":
    sys.exit(main())
