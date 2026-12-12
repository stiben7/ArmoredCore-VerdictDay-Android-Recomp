#!/usr/bin/env python3
"""Summarize a decrypted PS3 PPU ELF: segments, sections, imported PRX
modules/functions (by FNID), and embedded SPU ELF images.

Usage: python tools/elfinfo.py EBOOT.elf [out.json]
"""
import json
import struct
import sys

d = open(sys.argv[1], "rb").read()
u32 = lambda o: struct.unpack_from(">I", d, o)[0]
u64 = lambda o: struct.unpack_from(">Q", d, o)[0]

assert d[:4] == b"\x7fELF" and d[4] == 2 and d[5] == 2, "not ELF64 BE"
entry = u64(0x18)
phoff, shoff = u64(0x20), u64(0x28)
phnum, shnum, shstrndx = struct.unpack_from(">HHH", d, 0x38)[0], struct.unpack_from(">H", d, 0x3c)[0], struct.unpack_from(">H", d, 0x3e)[0]

segs = []
for i in range(phnum):
    t, fl, off, va, pa, fsz, msz, al = struct.unpack_from(">IIQQQQQQ", d, phoff + i * 0x38)
    segs.append(dict(type=hex(t), flags=fl, off=off, vaddr=va, filesz=fsz, memsz=msz))


def v2o(va):
    for s in segs:
        if s["type"] == "0x1" and s["vaddr"] <= va < s["vaddr"] + s["filesz"]:
            return s["off"] + va - s["vaddr"]
    return None


def cstr(va):
    o = v2o(va)
    return d[o:d.index(b"\0", o)].decode("latin1") if o is not None else "?"


secs = []
if shnum:
    so = shoff + shstrndx * 0x40
    stroff = u64(so + 0x18)
    for i in range(shnum):
        o = shoff + i * 0x40
        name, typ, fl, addr, off, size = struct.unpack_from(">IIQQQQ", d, o)
        secs.append(dict(name=d[stroff + name:d.index(b"\0", stroff + name)].decode(), addr=addr, off=off, size=size))

# PRX process param / sys_proc_prx_param segment (type 0x60000002) holds libstub table
imports = []
for s in segs:
    if s["type"] == "0x60000002":
        o = s["off"]
        size, magic, ver, _, libent_start, libent_end, libstub_start, libstub_end = struct.unpack_from(">IIIIIIII", d, o)
        p = libstub_start
        while p < libstub_end:
            so = v2o(p)
            ssize = d[so]
            nfunc = struct.unpack_from(">H", d, so + 6)[0]
            nvar = struct.unpack_from(">H", d, so + 8)[0]
            name_va = u32(so + 0x10)
            fnid_va = u32(so + 0x14)
            stub_va = u32(so + 0x18)
            fo = v2o(fnid_va)
            fnids = [hex(u32(fo + 4 * k)) for k in range(nfunc)]
            imports.append(dict(module=cstr(name_va), nfunc=nfunc, nvar=nvar, fnids=fnids, stubs=hex(stub_va)))
            p += ssize

# embedded SPU ELFs (machine 0x17)
spu = []
pos = 0
while True:
    pos = d.find(b"\x7fELF\x01\x02\x01", pos)
    if pos < 0:
        break
    mach = struct.unpack_from(">H", d, pos + 0x12)[0]
    if mach == 0x17:
        e_phoff = u32(pos + 0x1c)
        e_phnum = struct.unpack_from(">H", d, pos + 0x2c)[0]
        end = 0
        for k in range(e_phnum):
            t, off, va, pa, fsz, msz, fl, al = struct.unpack_from(">8I", d, pos + e_phoff + k * 32)
            end = max(end, off + fsz)
        spu.append(dict(file_off=pos, size=end, entry=hex(u32(pos + 0x18))))
    pos += 4

print("entry 0x%x" % entry)
for s in segs:
    print("seg type %-10s flags %d vaddr 0x%08x filesz 0x%08x memsz 0x%08x" % (s["type"], s["flags"], s["vaddr"], s["filesz"], s["memsz"]))
print("%d sections" % len(secs))
for s in secs:
    if s["size"]:
        print("  %-24s 0x%08x 0x%08x" % (s["name"], s["addr"], s["size"]))
print("%d imported modules, %d functions" % (len(imports), sum(i["nfunc"] for i in imports)))
for i in imports:
    print("  %-24s %4d funcs %2d vars" % (i["module"], i["nfunc"], i["nvar"]))
print("%d embedded SPU ELFs, %d bytes" % (len(spu), sum(s["size"] for s in spu)))
if len(sys.argv) > 2:
    json.dump(dict(entry=entry, segments=segs, sections=secs, imports=imports, spu=spu), open(sys.argv[2], "w"), indent=1)
