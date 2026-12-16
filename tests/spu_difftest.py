#!/usr/bin/env python3
"""Per-instruction differential test of recomp/spu_gen.py.

A reference model written directly from the SPU ISA in big-endian lane terms (independent
of the byte-reversed host layout the generated C uses) is run against the generated C for
random encodings and register values. Prints mismatches; exit status 1 if any.

usage: python tests/spu_difftest.py [cases per op] [--adb]     (--adb: run the arm64 code on a connected device)
"""
import math
import os
import random
import struct
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "recomp"))
import spu_gen as g  # noqa: E402

M32, M16, M64 = 0xFFFFFFFF, 0xFFFF, (1 << 64) - 1
RT, RA, RB, RC = 3, 4, 5, 6


def s(v, bits):
    v &= (1 << bits) - 1
    return v - (1 << bits) if v >> (bits - 1) else v


def W(q, i): return int.from_bytes(q[4 * i:4 * i + 4], "big")
def H(q, i): return int.from_bytes(q[2 * i:2 * i + 2], "big")
def D(q, i): return int.from_bytes(q[8 * i:8 * i + 8], "big")
def F(q, i):   # SPU single: no infinity or NaN, exponent 255 is an ordinary binade, denormals are 0
    w = W(q, i)
    e, m = w >> 23 & 255, w & 0x7FFFFF
    return (-1.0 if w >> 31 else 1.0) * (0.0 if e == 0 else (1 + m / 2.0 ** 23) * 2.0 ** (e - 127))
def DF(q, i): return struct.unpack(">d", q[8 * i:8 * i + 8])[0]
def fromW(ws): return b"".join((w & M32).to_bytes(4, "big") for w in ws)
def fromH(hs): return b"".join((h & M16).to_bytes(2, "big") for h in hs)
def fromB(bs): return bytes(x & 0xFF for x in bs)
def fromD(ds): return b"".join((d & M64).to_bytes(8, "big") for d in ds)
def f32(x):
    return F(encF(x), 0)
def encF(x):
    if abs(x) >= 2.0 ** 128:   # too large for the host format
        m, e = math.frexp(abs(x))
        return (0x80000000 * (x < 0) | (0x7FFFFFFF if e > 129 else 255 << 23 | int((m * 2 - 1) * 2 ** 23))).to_bytes(4, "big")
    return struct.pack(">f", x) if abs(x) < 3.4028235e38 else struct.pack(">f", math.copysign(3.4028234e38, x))
def fromF(fs): return b"".join(encF(x) for x in fs)
def fromDF(fs): return b"".join(struct.pack(">d", x) for x in fs)
def Q(q): return int.from_bytes(q, "big")
def fromQ(v): return (v & ((1 << 128) - 1)).to_bytes(16, "big")


def ww(f): return lambda a, b, c, t, o: fromW([f(W(a, i), W(b, i), W(c, i), W(t, i), o) for i in range(4)])
def hh(f): return lambda a, b, c, t, o: fromH([f(H(a, i), H(b, i), o) for i in range(8)])
def bb(f): return lambda a, b, c, t, o: fromB([f(a[i], b[i], o) for i in range(16)])
def ff(f): return lambda a, b, c, t, o: fromF([f(F(a, i), F(b, i), F(c, i), o) for i in range(4)])
def dd(f): return lambda a, b, c, t, o: fromDF([f(DF(a, i), DF(b, i), DF(c, i), DF(t, i)) for i in range(2)])
def q128(f): return lambda a, b, c, t, o: fromQ(f(Q(a), Q(b), o))


def cmpw(p): return ww(lambda x, y, z, t, o: M32 if p(x, y, o) else 0)
def cmph(p): return hh(lambda x, y, o: M16 if p(x, y, o) else 0)
def cmpb(p): return bb(lambda x, y, o: 0xFF if p(x, y, o) else 0)


def rotl(v, n, bits):
    n %= bits
    m = (1 << bits) - 1
    return ((v << n) | (v >> (bits - n))) & m if n else v


def gen_ctrl(size, addr):
    r = bytearray(range(0x10, 0x20))
    t = addr & 0xF & ~(size - 1)
    first = {1: 3, 2: 2, 4: 0, 8: 0}[size]  # preferred-slot byte positions
    for k in range(size):
        r[t + k] = first + k
    return bytes(r)


def shufb(a, b, c, t, o):
    ab = a + b
    r = []
    for x in c:
        if x & 0x80:
            r.append(0xFF if (x & 0xE0) == 0xC0 else 0x80 if (x & 0xE0) == 0xE0 else 0)
        else:
            r.append(ab[x & 0x1F])
    return bytes(r)


def rotqby(a, n): n &= 15; return bytes(a[(i + n) & 15] for i in range(16))
def rshby(a, n): return bytes(a[i - n] if i >= n else 0 for i in range(16))      # n 0..31
def lshby(a, n): return bytes(a[i + n] if i + n < 16 else 0 for i in range(16))  # n 0..31


def sat_s(x):
    if x != x: return 0x7FFFFFFF
    if x >= 2 ** 31: return 0x7FFFFFFF
    if x <= -2 ** 31: return 0x80000000
    return int(x)


def sat_u(x):
    if x != x or x <= 0: return 0
    if x >= 2 ** 32: return M32
    return int(x)


# the PC build multiplies and adds in two steps; its rounding is accepted too
TWO_STEP = {"fma": ff(lambda x, y, z, o: f32(x * y) + z), "fms": ff(lambda x, y, z, o: f32(x * y) - z),
            "fnms": ff(lambda x, y, z, o: z - f32(x * y))}

# o = fields object (F from spu_gen); each returns the 16 result bytes (BE)
REF = {
    "a": ww(lambda x, y, z, t, o: x + y), "sf": ww(lambda x, y, z, t, o: y - x),
    "ah": hh(lambda x, y, o: x + y), "sfh": hh(lambda x, y, o: y - x),
    "ai": ww(lambda x, y, z, t, o: x + o.si10), "sfi": ww(lambda x, y, z, t, o: o.si10 - x),
    "ahi": hh(lambda x, y, o: x + o.si10), "sfhi": hh(lambda x, y, o: o.si10 - x),
    "cg": ww(lambda x, y, z, t, o: (x + y) >> 32), "bg": ww(lambda x, y, z, t, o: 1 if y >= x else 0),
    "addx": ww(lambda x, y, z, t, o: x + y + (t & 1)), "sfx": ww(lambda x, y, z, t, o: y - x - (1 - (t & 1))),
    "cgx": ww(lambda x, y, z, t, o: (x + y + (t & 1)) >> 32),
    "bgx": ww(lambda x, y, z, t, o: 1 if y - x - (1 - (t & 1)) >= 0 else 0),
    "and": q128(lambda x, y, o: x & y), "or": q128(lambda x, y, o: x | y), "xor": q128(lambda x, y, o: x ^ y),
    "nand": q128(lambda x, y, o: ~(x & y)), "nor": q128(lambda x, y, o: ~(x | y)),
    "andc": q128(lambda x, y, o: x & ~y), "orc": q128(lambda x, y, o: x | ~y), "eqv": q128(lambda x, y, o: ~(x ^ y)),
    "andi": ww(lambda x, y, z, t, o: x & o.si10), "ori": ww(lambda x, y, z, t, o: x | o.si10),
    "xori": ww(lambda x, y, z, t, o: x ^ o.si10),
    "andhi": hh(lambda x, y, o: x & o.si10), "orhi": hh(lambda x, y, o: x | o.si10), "xorhi": hh(lambda x, y, o: x ^ o.si10),
    "andbi": bb(lambda x, y, o: x & o.i10), "orbi": bb(lambda x, y, o: x | o.i10), "xorbi": bb(lambda x, y, o: x ^ o.i10),
    "selb": lambda a, b, c, t, o: fromQ((Q(a) & ~Q(c)) | (Q(b) & Q(c))),
    "shufb": shufb,
    "ceq": cmpw(lambda x, y, o: x == y), "cgt": cmpw(lambda x, y, o: s(x, 32) > s(y, 32)), "clgt": cmpw(lambda x, y, o: x > y),
    "ceqh": cmph(lambda x, y, o: x == y), "cgth": cmph(lambda x, y, o: s(x, 16) > s(y, 16)), "clgth": cmph(lambda x, y, o: x > y),
    "ceqb": cmpb(lambda x, y, o: x == y), "cgtb": cmpb(lambda x, y, o: s(x, 8) > s(y, 8)), "clgtb": cmpb(lambda x, y, o: x > y),
    "ceqi": cmpw(lambda x, y, o: s(x, 32) == o.si10), "cgti": cmpw(lambda x, y, o: s(x, 32) > o.si10),
    "clgti": cmpw(lambda x, y, o: x > (o.si10 & M32)),
    "ceqhi": cmph(lambda x, y, o: s(x, 16) == o.si10), "cgthi": cmph(lambda x, y, o: s(x, 16) > o.si10),
    "clgthi": cmph(lambda x, y, o: x > (o.si10 & M16)),
    "ceqbi": cmpb(lambda x, y, o: x == o.i10 & 0xFF), "cgtbi": cmpb(lambda x, y, o: s(x, 8) > s(o.i10, 8)),
    "clgtbi": cmpb(lambda x, y, o: x > o.i10 & 0xFF),
    "rot": ww(lambda x, y, z, t, o: rotl(x, y & 31, 32)),
    "rotm": ww(lambda x, y, z, t, o: x >> ((-y) & 63) if (-y) & 63 < 32 else 0),
    "rotma": ww(lambda x, y, z, t, o: s(x, 32) >> min((-y) & 63, 31)),
    "shl": ww(lambda x, y, z, t, o: x << (y & 63) if y & 63 < 32 else 0),
    "roth": hh(lambda x, y, o: rotl(x, y & 15, 16)),
    "rothm": hh(lambda x, y, o: x >> ((-y) & 31) if (-y) & 31 < 16 else 0),
    "rotmah": hh(lambda x, y, o: s(x, 16) >> min((-y) & 31, 15)),
    "shlh": hh(lambda x, y, o: x << (y & 31) if y & 31 < 16 else 0),
    "roti": ww(lambda x, y, z, t, o: rotl(x, o.i7 & 31, 32)),
    "rotmi": ww(lambda x, y, z, t, o: x >> ((-o.i7) & 63) if (-o.i7) & 63 < 32 else 0),
    "rotmai": ww(lambda x, y, z, t, o: s(x, 32) >> min((-o.i7) & 63, 31)),
    "shli": ww(lambda x, y, z, t, o: x << (o.i7 & 63) if o.i7 & 63 < 32 else 0),
    "rothi": hh(lambda x, y, o: rotl(x, o.i7 & 15, 16)),
    "rothmi": hh(lambda x, y, o: x >> ((-o.i7) & 31) if (-o.i7) & 31 < 16 else 0),
    "rotmahi": hh(lambda x, y, o: s(x, 16) >> min((-o.i7) & 31, 15)),
    "shlhi": hh(lambda x, y, o: x << (o.i7 & 31) if o.i7 & 31 < 16 else 0),
    "rotqby": lambda a, b, c, t, o: rotqby(a, W(b, 0)),
    "rotqbybi": lambda a, b, c, t, o: rotqby(a, W(b, 0) >> 3),
    "rotqbyi": lambda a, b, c, t, o: rotqby(a, o.i7),
    "rotqmby": lambda a, b, c, t, o: rshby(a, (-W(b, 0)) & 31),
    "rotqmbybi": lambda a, b, c, t, o: rshby(a, (-(W(b, 0) >> 3)) & 31),
    "rotqmbyi": lambda a, b, c, t, o: rshby(a, (-o.i7) & 31),
    "shlqby": lambda a, b, c, t, o: lshby(a, W(b, 0) & 31),
    "shlqbybi": lambda a, b, c, t, o: lshby(a, (W(b, 0) >> 3) & 31),
    "shlqbyi": lambda a, b, c, t, o: lshby(a, o.i7 & 31),
    "rotqbi": lambda a, b, c, t, o: fromQ(rotl(Q(a), W(b, 0) & 7, 128)),
    "rotqbii": lambda a, b, c, t, o: fromQ(rotl(Q(a), o.i7 & 7, 128)),
    "rotqmbi": lambda a, b, c, t, o: fromQ(Q(a) >> ((-W(b, 0)) & 7)),
    "rotqmbii": lambda a, b, c, t, o: fromQ(Q(a) >> ((-o.i7) & 7)),
    "shlqbi": lambda a, b, c, t, o: fromQ(Q(a) << (W(b, 0) & 7)),
    "shlqbii": lambda a, b, c, t, o: fromQ(Q(a) << (o.i7 & 7)),
    "cbd": lambda a, b, c, t, o: gen_ctrl(1, W(a, 0) + o.i7), "chd": lambda a, b, c, t, o: gen_ctrl(2, W(a, 0) + o.i7),
    "cwd": lambda a, b, c, t, o: gen_ctrl(4, W(a, 0) + o.i7), "cdd": lambda a, b, c, t, o: gen_ctrl(8, W(a, 0) + o.i7),
    "cbx": lambda a, b, c, t, o: gen_ctrl(1, W(a, 0) + W(b, 0)), "chx": lambda a, b, c, t, o: gen_ctrl(2, W(a, 0) + W(b, 0)),
    "cwx": lambda a, b, c, t, o: gen_ctrl(4, W(a, 0) + W(b, 0)), "cdx": lambda a, b, c, t, o: gen_ctrl(8, W(a, 0) + W(b, 0)),
    "il": lambda a, b, c, t, o: fromW([o.si16] * 4), "ilhu": lambda a, b, c, t, o: fromW([o.i16 << 16] * 4),
    "ilh": lambda a, b, c, t, o: fromH([o.i16] * 8), "ila": lambda a, b, c, t, o: fromW([o.i18] * 4),
    "iohl": lambda a, b, c, t, o: fromW([W(t, i) | o.i16 for i in range(4)]),
    "fsmbi": lambda a, b, c, t, o: fromB([0xFF if (o.i16 >> (15 - i)) & 1 else 0 for i in range(16)]),
    "clz": ww(lambda x, y, z, t, o: 32 - x.bit_length()),
    "cntb": bb(lambda x, y, o: bin(x).count("1")),
    "absdb": bb(lambda x, y, o: abs(x - y)), "avgb": bb(lambda x, y, o: (x + y + 1) >> 1),
    "sumb": lambda a, b, c, t, o: fromH(sum(([sum(b[4 * i:4 * i + 4]), sum(a[4 * i:4 * i + 4])] for i in range(4)), [])),
    "xswd": lambda a, b, c, t, o: fromD([s(W(a, 2 * i + 1), 32) for i in range(2)]),
    "xshw": lambda a, b, c, t, o: fromW([s(H(a, 2 * i + 1), 16) for i in range(4)]),
    "xsbh": lambda a, b, c, t, o: fromH([s(a[2 * i + 1], 8) for i in range(8)]),
    "gb": lambda a, b, c, t, o: fromW([sum((W(a, i) & 1) << (3 - i) for i in range(4)), 0, 0, 0]),
    "gbh": lambda a, b, c, t, o: fromW([sum((H(a, i) & 1) << (7 - i) for i in range(8)), 0, 0, 0]),
    "gbb": lambda a, b, c, t, o: fromW([sum((a[i] & 1) << (15 - i) for i in range(16)), 0, 0, 0]),
    "fsm": lambda a, b, c, t, o: fromW([M32 if (W(a, 0) >> (3 - i)) & 1 else 0 for i in range(4)]),
    "fsmh": lambda a, b, c, t, o: fromH([M16 if (W(a, 0) >> (7 - i)) & 1 else 0 for i in range(8)]),
    "fsmb": lambda a, b, c, t, o: fromB([0xFF if (W(a, 0) >> (15 - i)) & 1 else 0 for i in range(16)]),
    "orx": lambda a, b, c, t, o: fromW([W(a, 0) | W(a, 1) | W(a, 2) | W(a, 3), 0, 0, 0]),
    "mpy": ww(lambda x, y, z, t, o: s(x, 16) * s(y, 16)),
    "mpyu": ww(lambda x, y, z, t, o: (x & M16) * (y & M16)),
    "mpyh": ww(lambda x, y, z, t, o: ((x >> 16) * (y & M16)) << 16),
    "mpys": ww(lambda x, y, z, t, o: (s(x, 16) * s(y, 16)) >> 16),
    "mpyhh": ww(lambda x, y, z, t, o: s(x >> 16, 16) * s(y >> 16, 16)),
    "mpyhhu": ww(lambda x, y, z, t, o: (x >> 16) * (y >> 16)),
    "mpyhha": ww(lambda x, y, z, t, o: t + s(x >> 16, 16) * s(y >> 16, 16)),
    "mpyhhau": ww(lambda x, y, z, t, o: t + (x >> 16) * (y >> 16)),
    "mpyi": ww(lambda x, y, z, t, o: s(x, 16) * o.si10),
    "mpyui": ww(lambda x, y, z, t, o: (x & M16) * (o.si10 & M16)),
    "mpya": ww(lambda x, y, z, t, o: s(x, 16) * s(y, 16) + z),
    "fa": ff(lambda x, y, z, o: x + y), "fs": ff(lambda x, y, z, o: x - y), "fm": ff(lambda x, y, z, o: x * y),
    "fma": ff(lambda x, y, z, o: x * y + z), "fms": ff(lambda x, y, z, o: x * y - z), "fnms": ff(lambda x, y, z, o: z - x * y),
    "fceq": ww(lambda x, y, z, t, o: M32 if F(fromW([x]), 0) == F(fromW([y]), 0) else 0),
    "fcgt": ww(lambda x, y, z, t, o: M32 if F(fromW([x]), 0) > F(fromW([y]), 0) else 0),
    "fcmeq": ww(lambda x, y, z, t, o: M32 if abs(F(fromW([x]), 0)) == abs(F(fromW([y]), 0)) else 0),
    "fcmgt": ww(lambda x, y, z, t, o: M32 if abs(F(fromW([x]), 0)) > abs(F(fromW([y]), 0)) else 0),
    "cflts": lambda a, b, c, t, o: fromW([sat_s(F(a, i) * 2.0 ** (173 - o.i8)) for i in range(4)]),
    "cfltu": lambda a, b, c, t, o: fromW([sat_u(F(a, i) * 2.0 ** (173 - o.i8)) for i in range(4)]),
    "csflt": lambda a, b, c, t, o: fromF([s(W(a, i), 32) * 2.0 ** (o.i8 - 155) for i in range(4)]),
    "cuflt": lambda a, b, c, t, o: fromF([W(a, i) * 2.0 ** (o.i8 - 155) for i in range(4)]),
    "fesd": lambda a, b, c, t, o: fromDF([F(a, 0), F(a, 2)]),
    "frds": lambda a, b, c, t, o: fromF([DF(a, 0), 0.0, DF(a, 1), 0.0]),
    "dfa": dd(lambda x, y, z, t: x + y), "dfs": dd(lambda x, y, z, t: x - y), "dfm": dd(lambda x, y, z, t: x * y),
    "dfma": dd(lambda x, y, z, t: x * y + t), "dfms": dd(lambda x, y, z, t: x * y - t),
    "dfnms": dd(lambda x, y, z, t: t - x * y), "dfnma": dd(lambda x, y, z, t: -(x * y + t)),
}
RRR = {"selb", "shufb", "mpya", "fma", "fms", "fnms"}
FLOAT = {"fa", "fs", "fm", "fma", "fms", "fnms", "fceq", "fcgt", "fcmeq", "fcmgt", "cflts", "cfltu", "fesd"}
DFLOAT = {"dfa", "dfs", "dfm", "dfma", "dfms", "dfnms", "dfnma", "frds"}


def encode(name, rnd):
    magn, value = next((m, v) for m, v, n in g.OPS if n == name)
    w = value << (21 + magn)
    if name in RRR:
        return w | (RT << 21) | (RB << 14) | (RA << 7) | RC
    if magn == 0:
        return w | (RB << 14) | (RA << 7) | RT
    if magn == 1:  # i8
        return w | (rnd.randrange(143, 187) << 14) | (RA << 7) | RT
    if magn == 2:  # i16
        return w | (rnd.randrange(1 << 16) << 7) | RT
    if magn == 3:  # i10
        return w | (rnd.randrange(1 << 10) << 14) | (RA << 7) | RT
    if magn == 4:  # i18
        return w | (rnd.randrange(1 << 18) << 7) | RT


def rand_q(rnd, kind):
    if kind == "f" and rnd.random() < 0.3:   # masks and huge numbers used as floats
        return fromW([rnd.choice([0, M32, 0x80000000, 0x7FFFFFFF, 0x7F800000, 0x3F800000, 0xFF812345, 0x7F7FFFFF, 0xC1200000]) for _ in range(4)])
    if kind == "f":
        return fromF([rnd.choice([rnd.uniform(-1e4, 1e4), rnd.uniform(-2, 2), float(rnd.randrange(-9, 9))]) for _ in range(4)])
    if kind == "d":
        return fromDF([rnd.uniform(-1e6, 1e6) for _ in range(2)])
    r = rnd.random()
    if r < 0.5:
        return bytes(rnd.randrange(256) for _ in range(16))
    if r < 0.8:
        return fromW([rnd.randrange(-80, 80) for _ in range(4)])
    return fromH([rnd.choice([0, 1, 0xFFFF, 0x8000, 0x7FFF, rnd.randrange(64)]) for _ in range(8)])


def main():
    n = int(sys.argv[1]) if len(sys.argv) > 1 else 40
    rnd = random.Random(1234)
    cases = []
    for name in sorted(REF):
        for k in range(n):
            w = encode(name, rnd)
            kind = "f" if name in FLOAT else "d" if name in DFLOAT else "i"
            regs = [rand_q(rnd, kind) for _ in range(4)]  # t, a, b, c
            if name.startswith("csflt") or name.startswith("cuflt"):
                regs = [rand_q(rnd, "i") for _ in range(4)]
            if k % 5 == 1:
                regs[2] = regs[1]  # equal operands for compares
            cases.append((name, w, regs))
    out = ['#include "spu.h"', "#include <stdio.h>", "u8 *G;", "#define SYNC memcpy(s->r, r, sizeof r)", "#define RELOAD memcpy(r, s->r, sizeof r)",
           "u32 spu_rdch(SPUContext *s, u32 ch) { return 0; }", "u32 spu_rchcnt(SPUContext *s, u32 ch) { return 0; }",
           "void spu_wrch(SPUContext *s, u32 ch, u32 v) {}", "int spu_stop(SPUContext *s, u32 c, u32 p) { return 1; }",
           "void spu_halt(SPUContext *s, u32 pc) {}", "void spu_bad(SPUContext *s, u32 pc, u32 i) {}",
           "static void ld(v128 *r, const char *h) { u8 b[16]; for (int i = 0; i < 16; i++) { unsigned x; sscanf(h + 2*i, \"%2x\", &x); b[i] = x; } for (int i = 0; i < 16; i++) r->u8[15-i] = b[i]; }",
           "static void pr(int k, v128 r) { printf(\"%d \", k); for (int i = 0; i < 16; i++) printf(\"%02x\", r.u8[15-i]); printf(\"\\n\"); }",
           "static SPUContext ctx;"]
    for k, (name, w, regs) in enumerate(cases):
        c = g.emit(name, g.F(w), 0x100, set(), 0, 0x40000)
        out.append("static __attribute__((noinline)) void c%d(void) { SPUContext *s = &ctx; const u32 B = 0; u32 pc; vq r[128]; u8 *ls = 0; (void)B;" % k)
        out.append("  ld(&s->r[%d], \"%s\"); ld(&s->r[%d], \"%s\"); ld(&s->r[%d], \"%s\"); ld(&s->r[%d], \"%s\");" %
                   (RT, regs[0].hex(), RA, regs[1].hex(), RB, regs[2].hex(), RC, regs[3].hex()))
        out.append("  RELOAD; %s pr(%d, v_of(r[%d])); }" % (c, k, RT))
    out.append("int main(void) {")
    out += ["  c%d();" % k for k in range(len(cases))]
    out.append("  return 0; }")
    tmp = os.path.join(ROOT, "build", "spu_difftest")
    os.makedirs(tmp, exist_ok=True)
    src = os.path.join(tmp, "t.c")
    exe = os.path.join(tmp, "t.exe")
    open(src, "w", newline="\n").write("\n".join(out) + "\n")
    run = [exe]
    if "--adb" in sys.argv:
        ndk = os.environ.get("NDK", "C:/android-ndk-r30")
        cc = ndk + "/toolchains/llvm/prebuilt/windows-x86_64/bin/clang.exe"
        subprocess.check_call([cc, "--target=aarch64-linux-android30", "-O1", "-w", "-fno-strict-aliasing", "-fwrapv",
                               "-ffp-contract=off", "-I" + os.path.join(ROOT, "runtime"), "-o", exe + ".arm64", src, "-lm"])
        subprocess.check_call(["adb", "push", exe + ".arm64", "/data/local/tmp/spu_difftest"], stdout=subprocess.DEVNULL)
        subprocess.check_call(["adb", "shell", "chmod 755 /data/local/tmp/spu_difftest"])
        run = ["adb", "shell", "/data/local/tmp/spu_difftest"]
    else:
        subprocess.check_call(["bash", os.path.join(ROOT, "tests", "hostcc.sh"), exe, src, "-I" + os.path.join(ROOT, "runtime"), "-O0"])
    got = {}
    for line in subprocess.run(run, capture_output=True, text=True).stdout.splitlines():
        k, h = line.split()
        got[int(k)] = bytes.fromhex(h)
    bad = {}
    for k, (name, w, regs) in enumerate(cases):
        t, a, b, c = regs
        want = REF[name](a, b, c, t, g.F(w))
        have = got.get(k)
        if have != want:
            if name in FLOAT and have is not None:  # allow 1 ulp of float slop from different rounding paths
                alt = TWO_STEP.get(name, REF[name])(a, b, c, t, g.F(w))
                ok = all(min(abs(W(have, i) - W(want, i)), abs(W(have, i) - W(alt, i))) <= 1 or
                         not (W(have, i) | W(want, i)) & M32 >> 1 for i in range(4))   # +0 and -0 are the same
                if ok:
                    continue
            bad.setdefault(name, []).append((w, regs, want, have))
    for name, lst in sorted(bad.items()):
        w, regs, want, have = lst[0]
        print("MISMATCH %-9s %d/%d  insn %08x t=%s a=%s b=%s c=%s\n   want %s\n   have %s" %
              (name, len(lst), n, w, regs[0].hex(), regs[1].hex(), regs[2].hex(), regs[3].hex(),
               want.hex(), have.hex() if have else None))
    print("%d ops, %d cases, %d ops mismatched" % (len(REF), len(cases), len(bad)))
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
