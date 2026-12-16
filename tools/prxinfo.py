#!/usr/bin/env python3
"""List the exports, imports, relocations and embedded SPU code of a decrypted PS3 PRX.

Usage: python -I tools/prxinfo.py module.prx [names.txt]     (names.txt: one function name per line, to resolve NIDs)
       python -I tools/prxinfo.py module.prx --elf out.elf BASE   (relocate to BASE (hex) and write a plain ELF for
                                                                   recomp/ppu_gen.py and the runtime's module loader)
       python -I tools/prxinfo.py module.prx --spu out.elf START END LS [ENTRY]   (raw SPU code in the library -> SPU ELF)
"""
import hashlib
import struct
import sys


def nid(name):
    salt = bytes([0x67, 0x59, 0x65, 0x99, 0x04, 0x25, 0x04, 0x90, 0x56, 0x64, 0x27, 0x49, 0x94, 0x89, 0x74, 0x1A])
    return struct.unpack("<I", hashlib.sha1(name.encode() + salt).digest()[:4])[0]


class Prx:
    def __init__(self, path):
        d = self.d = open(path, "rb").read()
        phoff = struct.unpack(">Q", d[0x20:0x28])[0]
        phnum = struct.unpack(">H", d[0x38:0x3A])[0]
        self.ph = [struct.unpack(">IIQQQQQQ", d[phoff + 56 * i:phoff + 56 * i + 56]) for i in range(phnum)]
        self.size = max(p[3] + p[6] for p in self.ph if p[0] == 1)
        self.m = bytearray((self.size + 0xFFF) & ~0xFFF)          # the image as loaded at address 0
        for p in self.ph:
            if p[0] == 1:
                self.m[p[3]:p[3] + p[5]] = d[p[2]:p[2] + p[5]]
        self.relocs = []
        loads = [p for p in self.ph if p[0] == 1]
        for p in self.ph:
            if p[0] != 0x700000A4:
                continue
            for o in range(p[2], p[2] + p[5], 24):
                off, unk, iv, ia, typ, ptr = struct.unpack(">QHBBIQ", d[o:o + 24])
                vbase = 0 if iv == 0xFF else loads[iv][3]
                self.relocs.append((loads[ia][3] + off, typ, vbase + ptr))
        for a, t, v in self.relocs:                              # apply for base 0
            self.apply(self.m, a, t, v)
        info = self.ph[0][4] - self.ph[0][2] + self.ph[0][3]
        self.info = info
        m = self.m
        self.name = m[info + 4:info + 32].split(b"\0")[0].decode()
        self.toc, self.exp0, self.exp1, self.imp0, self.imp1 = struct.unpack(">5I", m[info + 32:info + 52])

    @staticmethod
    def apply(m, a, t, v):
        if t == 1:
            m[a:a + 4] = struct.pack(">I", v & 0xFFFFFFFF)
        elif t == 4:
            m[a:a + 2] = struct.pack(">H", v & 0xFFFF)
        elif t == 5:
            m[a:a + 2] = struct.pack(">H", v >> 16 & 0xFFFF)
        elif t == 6:
            m[a:a + 2] = struct.pack(">H", (v >> 16) + (1 if v & 0x8000 else 0) & 0xFFFF)
        elif t == 10:
            w = struct.unpack(">I", m[a:a + 4])[0]
            m[a:a + 4] = struct.pack(">I", w & ~0x03FFFFFC | (v - a) & 0x03FFFFFC)
        elif t == 11:
            w = struct.unpack(">I", m[a:a + 4])[0]
            m[a:a + 4] = struct.pack(">I", w & ~0xFFFC | (v - a) & 0xFFFC)
        elif t == 38:
            m[a:a + 8] = struct.pack(">Q", v)
        elif t == 44:
            m[a:a + 8] = struct.pack(">Q", v - a & 0xFFFFFFFFFFFFFFFF)
        elif t == 57:
            w = struct.unpack(">H", m[a:a + 2])[0]
            m[a:a + 2] = struct.pack(">H", v & 0xFFFC | w & 3)
        else:
            raise SystemExit("relocation type %d at 0x%x not supported" % (t, a))

    def u32(self, a):
        return struct.unpack(">I", self.m[a:a + 4])[0]

    def cstr(self, a):
        return self.m[a:self.m.index(0, a)].decode("latin1")

    def exports(self):
        a = self.exp0
        while a < self.exp1:
            size, _, ver, attr, nf, nv, ntls = struct.unpack(">BBHHHHH", self.m[a:a + 12])
            name, nids, adds = struct.unpack(">III", self.m[a + 16:a + 28])
            yield (self.cstr(name) if name else "", [(self.u32(nids + 4 * i), self.u32(adds + 4 * i)) for i in range(nf)],
                   [(self.u32(nids + 4 * (nf + i)), self.u32(adds + 4 * (nf + i))) for i in range(nv)])
            a += size or 0x1C

    def imports(self):
        a = self.imp0
        while a < self.imp1:
            size, _, ver, attr, nf, nv, ntls = struct.unpack(">BBHHHHH", self.m[a:a + 12])
            name, nids, adds = struct.unpack(">III", self.m[a + 16:a + 28])
            yield self.cstr(name), [(self.u32(nids + 4 * i), adds + 4 * i) for i in range(nf)]
            a += size or 0x2C


def write_elf(p, out, base):
    """ELF64 with the two load segments relocated to `base`, a section header for the code, e_entry = first export's
    descriptor and, in e_flags' place nothing special: the module info stays at p_paddr of the first segment."""
    m = bytearray(p.size)
    for q in p.ph:
        if q[0] == 1:
            m[q[3]:q[3] + q[5]] = p.d[q[2]:q[2] + q[5]]
    for a, t, v in p.relocs:
        if t in (10, 11, 44):
            Prx.apply(m, a, t, v)                      # relative: the base cancels out
        else:
            Prx.apply(m, a, t, v + base)
    loads = [q for q in p.ph if q[0] == 1]
    opd = next(p.exports())[1][0][1]
    text_end = p.info                                  # read-only data starts with the module info
    hdr = 0x1000
    eh = b"\x7fELF" + bytes([2, 2, 1, 0x66]) + bytes(8)
    shoff = hdr + len(m)
    eh += struct.pack(">HHIQQQIHHHHHH", 2, 21, 1, base + opd, 64, shoff, 0, 64, 56, len(loads), 64, 2, 0)
    for q in loads:
        eh += struct.pack(">IIQQQQQQ", 1, q[1] & 7, hdr + q[3], base + q[3], base + p.info, q[5], q[6], 0x10000)
    sh = bytes(64) + struct.pack(">IIQQQQIIQQ", 0, 1, 6, base, hdr, text_end, 0, 0, 4, 0)
    open(out, "wb").write(eh.ljust(hdr, b"\0") + m + sh)
    print("wrote %s: base 0x%x, code 0x%x-0x%x, entry descriptor 0x%x" % (out, base, base, base + text_end, base + opd))


def write_spu(p, out, start, end, ls, entry=None):
    """ELF32 around raw SPU code embedded in the library, linked at local store address `ls`."""
    b = bytes(p.m[start:end])
    b += bytes(-len(b) % 16)
    eh = b"\x7fELF" + bytes([1, 2, 1, 0]) + bytes(8) + struct.pack(">HHIIIIIHHHHHH", 2, 23, 1, entry or ls, 52, 0, 0, 52, 32, 1, 0, 0, 0)
    eh += struct.pack(">IIIIIIII", 1, 128, ls, ls, len(b), len(b), 5, 128)
    open(out, "wb").write(eh.ljust(128, b"\0") + b)
    print("wrote %s: LS 0x%x-0x%x" % (out, ls, ls + len(b)))


if __name__ == "__main__":
    p = Prx(sys.argv[1])
    if len(sys.argv) > 4 and sys.argv[2] == "--elf":
        write_elf(p, sys.argv[3], int(sys.argv[4], 16))
        raise SystemExit
    if len(sys.argv) > 6 and sys.argv[2] == "--spu":
        write_spu(p, sys.argv[3], *(int(x, 16) for x in sys.argv[4:8]))
        raise SystemExit
    names = {}
    if len(sys.argv) > 2:
        for l in open(sys.argv[2], encoding="utf-8", errors="replace"):
            l = l.strip()
            if l:
                names[nid(l)] = l
    print("%s: %d bytes, toc 0x%x, %d relocations" % (p.name, p.size, p.toc, len(p.relocs)))
    for lib, f, v in p.exports():
        print("exports %s" % (lib or "(module)"))
        for n, a in f:
            print("  %08x %-60s desc 0x%x code 0x%x toc 0x%x" % (n, names.get(n, "?"), a, p.u32(a), p.u32(a + 4)))
        for n, a in v:
            print("  %08x var 0x%x" % (n, a))
    for lib, f in p.imports():
        print("imports %s" % lib)
        for n, a in f:
            print("  %08x %-60s slot 0x%x" % (n, names.get(n, "?"), a))
    i = p.m.find(b"\x7fELF")
    while i >= 0:
        print("embedded ELF at 0x%x, machine %d" % (i, struct.unpack(">H", p.m[i + 18:i + 20])[0]))
        i = p.m.find(b"\x7fELF", i + 1)
