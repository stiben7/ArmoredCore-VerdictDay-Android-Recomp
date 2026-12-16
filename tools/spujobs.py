#!/usr/bin/env python3
"""Extract the raw SPURS job binaries ("JOBCRT Ver14") embedded in a decrypted EBOOT as SPU ELFs linked at address 0.

Usage: python tools/spujobs.py EBOOT.elf outdir       -> outdir/job_<address>.elf, input for recomp/spu_gen.py
"""
import os
import struct
import sys

d = open(sys.argv[1], "rb").read()
phoff = struct.unpack(">Q", d[0x20:0x28])[0]
phnum = struct.unpack(">H", d[0x38:0x3A])[0]
seg = [struct.unpack(">IIQQQQQQ", d[phoff + 56 * i:phoff + 56 * i + 56]) for i in range(phnum)]
i = n = 0
while True:
    i = d.find(b"JOBCRT Ver", i + 1)
    if i < 0:
        break
    size = struct.unpack(">I", d[i + 12:i + 16])[0]
    b = i - 0x30                                     # the header is at offset 0x30 of the job
    if not size or d[b + 0x10:b + 0x14] != bytes.fromhex("44012850"):
        continue                                     # only the string in an error message
    size += 0x40
    va = next(s[3] + b - s[2] for s in seg if s[0] == 1 and s[2] <= b < s[2] + s[5])
    eh = b"\x7fELF" + bytes([1, 2, 1, 0]) + bytes(8) + struct.pack(">HHIIIIIHHHHHH", 2, 23, 1, 0x10, 52, 0, 0, 52, 32, 1, 0, 0, 0)
    eh += struct.pack(">IIIIIIII", 1, 128, 0, 0, size, size, 5, 128)
    open(os.path.join(sys.argv[2], "job_%x.elf" % va), "wb").write(eh.ljust(128, b"\0") + d[b:b + size])
    n += 1
print("%d jobs" % n)
