#!/usr/bin/env python3
"""Static recompiler: Cell SPU ELF images -> C (one function per image).

Each image becomes `void spu_img_<name>(SPUContext *s)`, which starts at s->pc (absolute LS
address) and runs until it leaves the image (indirect branch to an unknown address, stop,
or a channel operation that ends the program). Direct branches are gotos; indirect branches
(function returns, jump tables, calls through pointers) go through a switch over every known
entry point. Images can run at a load offset s->base (SPURS jobs are position independent).

usage: python recomp/spu_gen.py <out dir> <name>=<spu elf> ...
"""
import os
import struct
import sys


def sext(v, bits):
    return v - (1 << bits) if v & (1 << (bits - 1)) else v


# (magn, value, name) as in the SPU opcode map: index = insn >> 21, entry covers value << magn .. +2^magn
OPS = [
    (0, 0x0, "stop"), (0, 0x1, "lnop"), (0, 0x2, "sync"), (0, 0x3, "dsync"), (0, 0xc, "mfspr"), (0, 0xd, "rdch"),
    (0, 0xf, "rchcnt"), (0, 0x40, "sf"), (0, 0x41, "or"), (0, 0x42, "bg"), (0, 0x48, "sfh"), (0, 0x49, "nor"),
    (0, 0x53, "absdb"), (0, 0x58, "rot"), (0, 0x59, "rotm"), (0, 0x5a, "rotma"), (0, 0x5b, "shl"), (0, 0x5c, "roth"),
    (0, 0x5d, "rothm"), (0, 0x5e, "rotmah"), (0, 0x5f, "shlh"), (0, 0x78, "roti"), (0, 0x79, "rotmi"), (0, 0x7a, "rotmai"),
    (0, 0x7b, "shli"), (0, 0x7c, "rothi"), (0, 0x7d, "rothmi"), (0, 0x7e, "rotmahi"), (0, 0x7f, "shlhi"), (0, 0xc0, "a"),
    (0, 0xc1, "and"), (0, 0xc2, "cg"), (0, 0xc8, "ah"), (0, 0xc9, "nand"), (0, 0xd3, "avgb"), (0, 0x10c, "mtspr"),
    (0, 0x10d, "wrch"), (0, 0x128, "biz"), (0, 0x129, "binz"), (0, 0x12a, "bihz"), (0, 0x12b, "bihnz"), (0, 0x140, "stopd"),
    (0, 0x144, "stqx"), (0, 0x1a8, "bi"), (0, 0x1a9, "bisl"), (0, 0x1aa, "iret"), (0, 0x1ab, "bisled"), (0, 0x1ac, "hbr"),
    (0, 0x1b0, "gb"), (0, 0x1b1, "gbh"), (0, 0x1b2, "gbb"), (0, 0x1b4, "fsm"), (0, 0x1b5, "fsmh"), (0, 0x1b6, "fsmb"),
    (0, 0x1b8, "frest"), (0, 0x1b9, "frsqest"), (0, 0x1c4, "lqx"), (0, 0x1cc, "rotqbybi"), (0, 0x1cd, "rotqmbybi"),
    (0, 0x1cf, "shlqbybi"), (0, 0x1d4, "cbx"), (0, 0x1d5, "chx"), (0, 0x1d6, "cwx"), (0, 0x1d7, "cdx"), (0, 0x1d8, "rotqbi"),
    (0, 0x1d9, "rotqmbi"), (0, 0x1db, "shlqbi"), (0, 0x1dc, "rotqby"), (0, 0x1dd, "rotqmby"), (0, 0x1df, "shlqby"),
    (0, 0x1f0, "orx"), (0, 0x1f4, "cbd"), (0, 0x1f5, "chd"), (0, 0x1f6, "cwd"), (0, 0x1f7, "cdd"), (0, 0x1f8, "rotqbii"),
    (0, 0x1f9, "rotqmbii"), (0, 0x1fb, "shlqbii"), (0, 0x1fc, "rotqbyi"), (0, 0x1fd, "rotqmbyi"), (0, 0x1ff, "shlqbyi"),
    (0, 0x201, "nop"), (0, 0x240, "cgt"), (0, 0x241, "xor"), (0, 0x248, "cgth"), (0, 0x249, "eqv"), (0, 0x250, "cgtb"),
    (0, 0x253, "sumb"), (0, 0x258, "hgt"), (0, 0x2a5, "clz"), (0, 0x2a6, "xswd"), (0, 0x2ae, "xshw"), (0, 0x2b4, "cntb"),
    (0, 0x2b6, "xsbh"), (0, 0x2c0, "clgt"), (0, 0x2c1, "andc"), (0, 0x2c2, "fcgt"), (0, 0x2c3, "dfcgt"), (0, 0x2c4, "fa"),
    (0, 0x2c5, "fs"), (0, 0x2c6, "fm"), (0, 0x2c8, "clgth"), (0, 0x2c9, "orc"), (0, 0x2ca, "fcmgt"), (0, 0x2cb, "dfcmgt"),
    (0, 0x2cc, "dfa"), (0, 0x2cd, "dfs"), (0, 0x2ce, "dfm"), (0, 0x2d0, "clgtb"), (0, 0x2d8, "hlgt"), (0, 0x35c, "dfma"),
    (0, 0x35d, "dfms"), (0, 0x35e, "dfnms"), (0, 0x35f, "dfnma"), (0, 0x3c0, "ceq"), (0, 0x3ce, "mpyhhu"), (0, 0x340, "addx"),
    (0, 0x341, "sfx"), (0, 0x342, "cgx"), (0, 0x343, "bgx"), (0, 0x346, "mpyhha"), (0, 0x34e, "mpyhhau"), (0, 0x398, "fscrrd"),
    (0, 0x3b8, "fesd"), (0, 0x3b9, "frds"), (0, 0x3ba, "fscrwr"), (0, 0x3bf, "dftsv"), (0, 0x3c2, "fceq"), (0, 0x3c3, "dfceq"),
    (0, 0x3c4, "mpy"), (0, 0x3c5, "mpyh"), (0, 0x3c6, "mpyhh"), (0, 0x3c7, "mpys"), (0, 0x3c8, "ceqh"), (0, 0x3ca, "fcmeq"),
    (0, 0x3cb, "dfcmeq"), (0, 0x3cc, "mpyu"), (0, 0x3d0, "ceqb"), (0, 0x3d4, "fi"), (0, 0x3d8, "heq"),
    (1, 0x1d8, "cflts"), (1, 0x1d9, "cfltu"), (1, 0x1da, "csflt"), (1, 0x1db, "cuflt"),
    (2, 0x40, "brz"), (2, 0x41, "stqa"), (2, 0x42, "brnz"), (2, 0x44, "brhz"), (2, 0x46, "brhnz"), (2, 0x47, "stqr"),
    (2, 0x60, "bra"), (2, 0x61, "lqa"), (2, 0x62, "brasl"), (2, 0x64, "br"), (2, 0x65, "fsmbi"), (2, 0x66, "brsl"),
    (2, 0x67, "lqr"), (2, 0x81, "il"), (2, 0x82, "ilhu"), (2, 0x83, "ilh"), (2, 0xc1, "iohl"),
    (3, 0x4, "ori"), (3, 0x5, "orhi"), (3, 0x6, "orbi"), (3, 0xc, "sfi"), (3, 0xd, "sfhi"), (3, 0x14, "andi"),
    (3, 0x15, "andhi"), (3, 0x16, "andbi"), (3, 0x1c, "ai"), (3, 0x1d, "ahi"), (3, 0x24, "stqd"), (3, 0x34, "lqd"),
    (3, 0x44, "xori"), (3, 0x45, "xorhi"), (3, 0x46, "xorbi"), (3, 0x4c, "cgti"), (3, 0x4d, "cgthi"), (3, 0x4e, "cgtbi"),
    (3, 0x4f, "hgti"), (3, 0x5c, "clgti"), (3, 0x5d, "clgthi"), (3, 0x5e, "clgtbi"), (3, 0x5f, "hlgti"), (3, 0x74, "mpyi"),
    (3, 0x75, "mpyui"), (3, 0x7c, "ceqi"), (3, 0x7d, "ceqhi"), (3, 0x7e, "ceqbi"), (3, 0x7f, "heqi"),
    (4, 0x8, "hbra"), (4, 0x9, "hbrr"), (4, 0x21, "ila"),
    (7, 0x8, "selb"), (7, 0xb, "shufb"), (7, 0xc, "mpya"), (7, 0xd, "fnms"), (7, 0xe, "fma"), (7, 0xf, "fms"),
]
TABLE = [None] * 2048
for magn, value, name in OPS:
    for i in range(1 << magn):
        TABLE[(value << magn) | i] = name


def decode(w):
    return TABLE[w >> 21]


class F:
    """instruction fields"""

    def __init__(self, w):
        self.w = w
        self.rt = w & 0x7F
        self.ra = (w >> 7) & 0x7F
        self.rb = (w >> 14) & 0x7F
        self.rt4 = (w >> 21) & 0x7F
        self.rc = w & 0x7F
        self.i7 = (w >> 14) & 0x7F
        self.si7 = sext(self.i7, 7)
        self.i8 = (w >> 14) & 0xFF
        self.i10 = (w >> 14) & 0x3FF
        self.si10 = sext(self.i10, 10)
        self.i16 = (w >> 7) & 0xFFFF
        self.si16 = sext(self.i16, 16)
        self.i18 = (w >> 7) & 0x3FFFF


def R(n):
    return "s->r[%d]" % n


def lanes(rt, n, view, expr, srcs=("a",), regs=None, cast=""):
    """t.view[i] = expr for i < n, reading the listed registers as a, b, c."""
    decl = ", ".join("%s = %s" % (nm, R(r)) for nm, r in zip(srcs, regs))
    body = "%s(%s)" % (cast, expr) if cast else expr
    return "{ v128 %s, t; for (int i = 0; i < %d; i++) t.%s[i] = %s; %s = t; }" % (decl, n, view, body, R(rt))


def rr(f, n, view, expr, cast=""):
    return lanes(f.rt, n, view, expr, ("a", "b"), (f.ra, f.rb), cast)


def r1(f, n, view, expr, cast=""):
    return lanes(f.rt, n, view, expr, ("a",), (f.ra,), cast)


def emit(name, f, a, labels, text_lo, text_hi):
    """C for one instruction at image address a (s->base is added at run time)."""
    rt, ra, rb = f.rt, f.ra, f.rb
    si10, i7 = f.si10, f.i7

    def jump(t):
        t &= 0x3FFFC
        if t in labels:
            return "goto L_%05x;" % t
        return "{ s->pc = B + 0x%x; return; }" % t

    def jump_abs(t):  # absolute LS target (bra/brasl): goes through dispatch
        return "{ pc = 0x%x; goto dispatch; }" % (t & 0x3FFFC)

    def ind(expr):
        return "{ pc = (%s) & 0x3FFFC; goto dispatch; }" % expr

    u10 = si10 & 0xFFFFFFFF
    h10 = si10 & 0xFFFF
    b10 = f.i10 & 0xFF
    m = {
        # ---- control
        "lnop": "", "nop": "", "sync": "", "dsync": "", "hbr": "", "hbra": "", "hbrr": "", "mtspr": "", "fscrwr": "",
        "stop": "if (spu_stop(s, 0x%x, B + 0x%x)) return;" % (f.w & 0x3FFF, a + 4),
        "stopd": "if (spu_stop(s, 0x3FFF, B + 0x%x)) return;" % (a + 4),
        "mfspr": "%s = v_pref(0);" % R(rt),
        "fscrrd": "memset(&%s, 0, 16);" % R(rt),
        "rdch": "%s = v_pref(spu_rdch(s, %d));" % (R(rt), ra),
        "rchcnt": "%s = v_pref(spu_rchcnt(s, %d));" % (R(rt), ra),
        "wrch": "spu_wrch(s, %d, %s.u32[3]);" % (ra, R(rt)),
        "br": jump(a + f.si16 * 4),
        "bra": jump_abs(f.i16 << 2),
        "brsl": "%s = v_pref(B + 0x%x); %s" % (R(rt), a + 4, jump(a + f.si16 * 4)),
        "brasl": "%s = v_pref(B + 0x%x); %s" % (R(rt), a + 4, jump_abs(f.i16 << 2)),
        "brz": "if (%s.u32[3] == 0) %s" % (R(rt), jump(a + f.si16 * 4)),
        "brnz": "if (%s.u32[3] != 0) %s" % (R(rt), jump(a + f.si16 * 4)),
        "brhz": "if (%s.u16[6] == 0) %s" % (R(rt), jump(a + f.si16 * 4)),
        "brhnz": "if (%s.u16[6] != 0) %s" % (R(rt), jump(a + f.si16 * 4)),
        "bi": ind("%s.u32[3]" % R(ra)),
        "bisled": ind("%s.u32[3]" % R(ra)),
        "iret": ind("s->srr0"),
        "bisl": "{ u32 t_ = %s.u32[3]; %s = v_pref(B + 0x%x); %s }" % (R(ra), R(rt), a + 4, ind("t_")),
        "biz": "if (%s.u32[3] == 0) %s" % (R(rt), ind("%s.u32[3]" % R(ra))),
        "binz": "if (%s.u32[3] != 0) %s" % (R(rt), ind("%s.u32[3]" % R(ra))),
        "bihz": "if (%s.u16[6] == 0) %s" % (R(rt), ind("%s.u32[3]" % R(ra))),
        "bihnz": "if (%s.u16[6] != 0) %s" % (R(rt), ind("%s.u32[3]" % R(ra))),
        "heq": "if (%s.u32[3] == %s.u32[3]) spu_halt(s, B + 0x%x);" % (R(ra), R(rb), a),
        "hgt": "if (%s.s32[3] > %s.s32[3]) spu_halt(s, B + 0x%x);" % (R(ra), R(rb), a),
        "hlgt": "if (%s.u32[3] > %s.u32[3]) spu_halt(s, B + 0x%x);" % (R(ra), R(rb), a),
        "heqi": "if (%s.s32[3] == %d) spu_halt(s, B + 0x%x);" % (R(ra), si10, a),
        "hgti": "if (%s.s32[3] > %d) spu_halt(s, B + 0x%x);" % (R(ra), si10, a),
        "hlgti": "if (%s.u32[3] > 0x%xu) spu_halt(s, B + 0x%x);" % (R(ra), u10, a),
        # ---- memory
        "lqd": "%s = ls_rdq(s, %s.u32[3] + %d);" % (R(rt), R(ra), si10 * 16),
        "lqx": "%s = ls_rdq(s, %s.u32[3] + %s.u32[3]);" % (R(rt), R(ra), R(rb)),
        "lqa": "%s = ls_rdq(s, 0x%x);" % (R(rt), (f.i16 << 2) & 0x3FFF0),
        "lqr": "%s = ls_rdq(s, B + 0x%x);" % (R(rt), (a + f.si16 * 4) & 0x3FFF0),
        "stqd": "ls_wrq(s, %s.u32[3] + %d, %s);" % (R(ra), si10 * 16, R(rt)),
        "stqx": "ls_wrq(s, %s.u32[3] + %s.u32[3], %s);" % (R(ra), R(rb), R(rt)),
        "stqa": "ls_wrq(s, 0x%x, %s);" % ((f.i16 << 2) & 0x3FFF0, R(rt)),
        "stqr": "ls_wrq(s, B + 0x%x, %s);" % ((a + f.si16 * 4) & 0x3FFF0, R(rt)),
        "cbd": "%s = spu_gen_ctrl(1, %s.u32[3] + %d);" % (R(rt), R(ra), i7),
        "chd": "%s = spu_gen_ctrl(2, %s.u32[3] + %d);" % (R(rt), R(ra), i7),
        "cwd": "%s = spu_gen_ctrl(4, %s.u32[3] + %d);" % (R(rt), R(ra), i7),
        "cdd": "%s = spu_gen_ctrl(8, %s.u32[3] + %d);" % (R(rt), R(ra), i7),
        "cbx": "%s = spu_gen_ctrl(1, %s.u32[3] + %s.u32[3]);" % (R(rt), R(ra), R(rb)),
        "chx": "%s = spu_gen_ctrl(2, %s.u32[3] + %s.u32[3]);" % (R(rt), R(ra), R(rb)),
        "cwx": "%s = spu_gen_ctrl(4, %s.u32[3] + %s.u32[3]);" % (R(rt), R(ra), R(rb)),
        "cdx": "%s = spu_gen_ctrl(8, %s.u32[3] + %s.u32[3]);" % (R(rt), R(ra), R(rb)),
        # ---- constants
        "il": "%s = v_splat32(0x%xu);" % (R(rt), f.si16 & 0xFFFFFFFF),
        "ilhu": "%s = v_splat32(0x%xu);" % (R(rt), f.i16 << 16),
        "ilh": "%s = v_splat32(0x%xu);" % (R(rt), f.i16 | (f.i16 << 16)),
        "ila": "%s = v_splat32(0x%xu);" % (R(rt), f.i18),
        "iohl": "for (int i = 0; i < 4; i++) %s.u32[i] |= 0x%xu;" % (R(rt), f.i16),
        "fsmbi": "{ v128 t; for (int i = 0; i < 16; i++) t.u8[i] = (0x%x >> i) & 1 ? 0xFF : 0; %s = t; }" % (f.i16, R(rt)),
        # ---- integer, words
        "a": rr(f, 4, "u32", "a.u32[i] + b.u32[i]"),
        "sf": rr(f, 4, "u32", "b.u32[i] - a.u32[i]"),
        "ah": rr(f, 8, "u16", "a.u16[i] + b.u16[i]", "(u16)"),
        "sfh": rr(f, 8, "u16", "b.u16[i] - a.u16[i]", "(u16)"),
        "ai": r1(f, 4, "u32", "a.u32[i] + 0x%xu" % u10),
        "ahi": r1(f, 8, "u16", "a.u16[i] + 0x%x" % h10, "(u16)"),
        "sfi": r1(f, 4, "u32", "0x%xu - a.u32[i]" % u10),
        "sfhi": r1(f, 8, "u16", "0x%x - a.u16[i]" % h10, "(u16)"),
        "cg": rr(f, 4, "u32", "(u32)(((u64)a.u32[i] + b.u32[i]) >> 32)"),
        "bg": rr(f, 4, "u32", "a.u32[i] <= b.u32[i] ? 1u : 0u"),
        "addx": lanes(rt, 4, "u32", "a.u32[i] + b.u32[i] + (c.u32[i] & 1)", ("a", "b", "c"), (ra, rb, rt)),
        "sfx": lanes(rt, 4, "u32", "b.u32[i] - a.u32[i] - (1 - (c.u32[i] & 1))", ("a", "b", "c"), (ra, rb, rt)),
        "cgx": lanes(rt, 4, "u32", "(u32)(((u64)a.u32[i] + b.u32[i] + (c.u32[i] & 1)) >> 32)", ("a", "b", "c"), (ra, rb, rt)),
        "bgx": lanes(rt, 4, "u32", "((s64)b.u32[i] - (s64)a.u32[i] - (s64)(1 - (c.u32[i] & 1))) >= 0 ? 1u : 0u", ("a", "b", "c"), (ra, rb, rt)),
        "and": rr(f, 2, "u64", "a.u64[i] & b.u64[i]"),
        "or": rr(f, 2, "u64", "a.u64[i] | b.u64[i]"),
        "xor": rr(f, 2, "u64", "a.u64[i] ^ b.u64[i]"),
        "nand": rr(f, 2, "u64", "~(a.u64[i] & b.u64[i])"),
        "nor": rr(f, 2, "u64", "~(a.u64[i] | b.u64[i])"),
        "andc": rr(f, 2, "u64", "a.u64[i] & ~b.u64[i]"),
        "orc": rr(f, 2, "u64", "a.u64[i] | ~b.u64[i]"),
        "eqv": rr(f, 2, "u64", "~(a.u64[i] ^ b.u64[i])"),
        "andi": r1(f, 4, "u32", "a.u32[i] & 0x%xu" % u10),
        "ori": r1(f, 4, "u32", "a.u32[i] | 0x%xu" % u10),
        "xori": r1(f, 4, "u32", "a.u32[i] ^ 0x%xu" % u10),
        "andhi": r1(f, 8, "u16", "a.u16[i] & 0x%x" % h10, "(u16)"),
        "orhi": r1(f, 8, "u16", "a.u16[i] | 0x%x" % h10, "(u16)"),
        "xorhi": r1(f, 8, "u16", "a.u16[i] ^ 0x%x" % h10, "(u16)"),
        "andbi": r1(f, 16, "u8", "a.u8[i] & 0x%x" % b10, "(u8)"),
        "orbi": r1(f, 16, "u8", "a.u8[i] | 0x%x" % b10, "(u8)"),
        "xorbi": r1(f, 16, "u8", "a.u8[i] ^ 0x%x" % b10, "(u8)"),
        "selb": "{ v128 a = %s, b = %s, c = %s, t; for (int i = 0; i < 2; i++) t.u64[i] = (a.u64[i] & ~c.u64[i]) | (b.u64[i] & c.u64[i]); %s = t; }" % (R(ra), R(rb), R(f.rc), R(f.rt4)),
        "shufb": "%s = spu_shufb(%s, %s, %s);" % (R(f.rt4), R(ra), R(rb), R(f.rc)),
        # ---- compares
        "ceq": rr(f, 4, "u32", "a.u32[i] == b.u32[i] ? ~0u : 0u"),
        "ceqh": rr(f, 8, "u16", "a.u16[i] == b.u16[i] ? 0xFFFF : 0", "(u16)"),
        "ceqb": rr(f, 16, "u8", "a.u8[i] == b.u8[i] ? 0xFF : 0", "(u8)"),
        "cgt": rr(f, 4, "u32", "a.s32[i] > b.s32[i] ? ~0u : 0u"),
        "cgth": rr(f, 8, "u16", "a.s16[i] > b.s16[i] ? 0xFFFF : 0", "(u16)"),
        "cgtb": rr(f, 16, "u8", "a.s8[i] > b.s8[i] ? 0xFF : 0", "(u8)"),
        "clgt": rr(f, 4, "u32", "a.u32[i] > b.u32[i] ? ~0u : 0u"),
        "clgth": rr(f, 8, "u16", "a.u16[i] > b.u16[i] ? 0xFFFF : 0", "(u16)"),
        "clgtb": rr(f, 16, "u8", "a.u8[i] > b.u8[i] ? 0xFF : 0", "(u8)"),
        "ceqi": r1(f, 4, "u32", "a.s32[i] == %d ? ~0u : 0u" % si10),
        "ceqhi": r1(f, 8, "u16", "a.s16[i] == %d ? 0xFFFF : 0" % sext(h10, 16), "(u16)"),
        "ceqbi": r1(f, 16, "u8", "a.u8[i] == 0x%x ? 0xFF : 0" % b10, "(u8)"),
        "cgti": r1(f, 4, "u32", "a.s32[i] > %d ? ~0u : 0u" % si10),
        "cgthi": r1(f, 8, "u16", "a.s16[i] > %d ? 0xFFFF : 0" % sext(h10, 16), "(u16)"),
        "cgtbi": r1(f, 16, "u8", "a.s8[i] > %d ? 0xFF : 0" % sext(b10, 8), "(u8)"),
        "clgti": r1(f, 4, "u32", "a.u32[i] > 0x%xu ? ~0u : 0u" % u10),
        "clgthi": r1(f, 8, "u16", "a.u16[i] > 0x%x ? 0xFFFF : 0" % h10, "(u16)"),
        "clgtbi": r1(f, 16, "u8", "a.u8[i] > 0x%x ? 0xFF : 0" % b10, "(u8)"),
        # ---- shifts and rotates (count from the same lane of rb, or the immediate)
        "rot": rr(f, 4, "u32", "(a.u32[i] << (b.u32[i] & 31)) | (a.u32[i] >> ((32 - (b.u32[i] & 31)) & 31))"),
        "rotm": rr(f, 4, "u32", "(u32)((u64)a.u32[i] >> ((0 - b.u32[i]) & 63))"),
        "rotma": rr(f, 4, "s32", "(s32)((s64)a.s32[i] >> ((0 - b.u32[i]) & 63))"),
        "shl": rr(f, 4, "u32", "(u32)((u64)a.u32[i] << (b.u32[i] & 63))"),
        "roth": rr(f, 8, "u16", "(a.u16[i] << (b.u16[i] & 15)) | (a.u16[i] >> ((16 - (b.u16[i] & 15)) & 15))", "(u16)"),
        "rothm": rr(f, 8, "u16", "(u32)a.u16[i] >> ((0 - b.u16[i]) & 31)", "(u16)"),
        "rotmah": rr(f, 8, "s16", "(s32)a.s16[i] >> ((0 - b.u16[i]) & 31)", "(s16)"),
        "shlh": rr(f, 8, "u16", "(u32)a.u16[i] << (b.u16[i] & 31)", "(u16)"),
        "roti": r1(f, 4, "u32", "(a.u32[i] << %d) | (a.u32[i] >> %d)" % (i7 & 31, (32 - (i7 & 31)) & 31) if i7 & 31 else "a.u32[i]"),
        "rotmi": r1(f, 4, "u32", "(u32)((u64)a.u32[i] >> %d)" % ((-i7) & 63)),
        "rotmai": r1(f, 4, "s32", "(s32)((s64)a.s32[i] >> %d)" % ((-i7) & 63)),
        "shli": r1(f, 4, "u32", "(u32)((u64)a.u32[i] << %d)" % (i7 & 63)),
        "rothi": r1(f, 8, "u16", "(a.u16[i] << %d) | (a.u16[i] >> %d)" % (i7 & 15, (16 - (i7 & 15)) & 15) if i7 & 15 else "a.u16[i]", "(u16)"),
        "rothmi": r1(f, 8, "u16", "(u32)a.u16[i] >> %d" % ((-i7) & 31), "(u16)"),
        "rotmahi": r1(f, 8, "s16", "(s32)a.s16[i] >> %d" % ((-i7) & 31), "(s16)"),
        "shlhi": r1(f, 8, "u16", "(u32)a.u16[i] << %d" % (i7 & 31), "(u16)"),
        "rotqby": "%s = spu_rotqby(%s, %s.u32[3]);" % (R(rt), R(ra), R(rb)),
        "rotqbybi": "%s = spu_rotqby(%s, %s.u32[3] >> 3);" % (R(rt), R(ra), R(rb)),
        "rotqbyi": "%s = spu_rotqby(%s, %d);" % (R(rt), R(ra), i7 & 15),
        "rotqmby": "%s = spu_rotqmby(%s, (0 - %s.u32[3]) & 31);" % (R(rt), R(ra), R(rb)),
        "rotqmbybi": "%s = spu_rotqmby(%s, (0 - (%s.u32[3] >> 3)) & 31);" % (R(rt), R(ra), R(rb)),
        "rotqmbyi": "%s = spu_rotqmby(%s, %d);" % (R(rt), R(ra), (-i7) & 31),
        "shlqby": "%s = spu_shlqby(%s, %s.u32[3] & 31);" % (R(rt), R(ra), R(rb)),
        "shlqbybi": "%s = spu_shlqby(%s, (%s.u32[3] >> 3) & 31);" % (R(rt), R(ra), R(rb)),
        "shlqbyi": "%s = spu_shlqby(%s, %d);" % (R(rt), R(ra), i7 & 31),
        "rotqbi": "%s = spu_rotqbi(%s, %s.u32[3]);" % (R(rt), R(ra), R(rb)),
        "rotqbii": "%s = spu_rotqbi(%s, %d);" % (R(rt), R(ra), i7 & 7),
        "rotqmbi": "%s = spu_rotqmbi(%s, 0 - %s.u32[3]);" % (R(rt), R(ra), R(rb)),
        "rotqmbii": "%s = spu_rotqmbi(%s, %d);" % (R(rt), R(ra), (-i7) & 7),
        "shlqbi": "%s = spu_shlqbi(%s, %s.u32[3]);" % (R(rt), R(ra), R(rb)),
        "shlqbii": "%s = spu_shlqbi(%s, %d);" % (R(rt), R(ra), i7 & 7),
        # ---- misc integer
        "clz": r1(f, 4, "u32", "a.u32[i] ? (u32)__builtin_clz(a.u32[i]) : 32u"),
        "cntb": r1(f, 16, "u8", "__builtin_popcount(a.u8[i])", "(u8)"),
        "absdb": rr(f, 16, "u8", "a.u8[i] > b.u8[i] ? a.u8[i] - b.u8[i] : b.u8[i] - a.u8[i]", "(u8)"),
        "avgb": rr(f, 16, "u8", "(a.u8[i] + b.u8[i] + 1) >> 1", "(u8)"),
        "sumb": "{ v128 a = %s, b = %s, t; for (int i = 0; i < 4; i++) { t.u16[2*i+1] = b.u8[4*i] + b.u8[4*i+1] + b.u8[4*i+2] + b.u8[4*i+3]; t.u16[2*i] = a.u8[4*i] + a.u8[4*i+1] + a.u8[4*i+2] + a.u8[4*i+3]; } %s = t; }" % (R(ra), R(rb), R(rt)),
        "xswd": r1(f, 2, "s64", "(s64)a.s32[2*i]"),
        "xshw": r1(f, 4, "s32", "(s32)a.s16[2*i]"),
        "xsbh": r1(f, 8, "s16", "(s16)a.s8[2*i]"),
        "gb": "{ v128 a = %s; u32 x = 0; for (int i = 0; i < 4; i++) x |= (a.u32[i] & 1) << i; %s = v_pref(x); }" % (R(ra), R(rt)),
        "gbh": "{ v128 a = %s; u32 x = 0; for (int i = 0; i < 8; i++) x |= (a.u16[i] & 1u) << i; %s = v_pref(x); }" % (R(ra), R(rt)),
        "gbb": "{ v128 a = %s; u32 x = 0; for (int i = 0; i < 16; i++) x |= (a.u8[i] & 1u) << i; %s = v_pref(x); }" % (R(ra), R(rt)),
        "fsm": "{ u32 x = %s.u32[3]; v128 t; for (int i = 0; i < 4; i++) t.u32[i] = (x >> i) & 1 ? ~0u : 0u; %s = t; }" % (R(ra), R(rt)),
        "fsmh": "{ u32 x = %s.u32[3]; v128 t; for (int i = 0; i < 8; i++) t.u16[i] = (x >> i) & 1 ? 0xFFFF : 0; %s = t; }" % (R(ra), R(rt)),
        "fsmb": "{ u32 x = %s.u16[6]; v128 t; for (int i = 0; i < 16; i++) t.u8[i] = (x >> i) & 1 ? 0xFF : 0; %s = t; }" % (R(ra), R(rt)),
        "orx": "{ v128 a = %s; %s = v_pref(a.u32[0] | a.u32[1] | a.u32[2] | a.u32[3]); }" % (R(ra), R(rt)),
        # ---- multiplies (16 x 16 on halfwords of each word: low = u16[2i], high = u16[2i+1])
        "mpy": rr(f, 4, "s32", "(s32)a.s16[2*i] * b.s16[2*i]"),
        "mpyu": rr(f, 4, "u32", "(u32)a.u16[2*i] * b.u16[2*i]"),
        "mpyh": rr(f, 4, "u32", "((u32)a.u16[2*i+1] * b.u16[2*i]) << 16"),
        "mpys": rr(f, 4, "s32", "((s32)a.s16[2*i] * b.s16[2*i]) >> 16"),
        "mpyhh": rr(f, 4, "s32", "(s32)a.s16[2*i+1] * b.s16[2*i+1]"),
        "mpyhhu": rr(f, 4, "u32", "(u32)a.u16[2*i+1] * b.u16[2*i+1]"),
        "mpyhha": lanes(rt, 4, "s32", "c.s32[i] + (s32)a.s16[2*i+1] * b.s16[2*i+1]", ("a", "b", "c"), (ra, rb, rt)),
        "mpyhhau": lanes(rt, 4, "u32", "c.u32[i] + (u32)a.u16[2*i+1] * b.u16[2*i+1]", ("a", "b", "c"), (ra, rb, rt)),
        "mpyi": r1(f, 4, "s32", "(s32)a.s16[2*i] * %d" % sext(h10, 16)),
        "mpyui": r1(f, 4, "u32", "(u32)a.u16[2*i] * 0x%xu" % h10),
        "mpya": lanes(f.rt4, 4, "s32", "(s32)a.s16[2*i] * b.s16[2*i] + c.s32[i]", ("a", "b", "c"), (ra, rb, f.rc)),
        # ---- single precision
        "fa": rr(f, 4, "f32", "a.f32[i] + b.f32[i]"),
        "fs": rr(f, 4, "f32", "a.f32[i] - b.f32[i]"),
        "fm": rr(f, 4, "f32", "a.f32[i] * b.f32[i]"),
        "fma": lanes(f.rt4, 4, "f32", "a.f32[i] * b.f32[i] + c.f32[i]", ("a", "b", "c"), (ra, rb, f.rc)),
        "fms": lanes(f.rt4, 4, "f32", "a.f32[i] * b.f32[i] - c.f32[i]", ("a", "b", "c"), (ra, rb, f.rc)),
        "fnms": lanes(f.rt4, 4, "f32", "c.f32[i] - a.f32[i] * b.f32[i]", ("a", "b", "c"), (ra, rb, f.rc)),
        "fceq": rr(f, 4, "u32", "a.f32[i] == b.f32[i] ? ~0u : 0u"),
        "fcgt": rr(f, 4, "u32", "a.f32[i] > b.f32[i] ? ~0u : 0u"),
        "fcmeq": rr(f, 4, "u32", "fabsf(a.f32[i]) == fabsf(b.f32[i]) ? ~0u : 0u"),
        "fcmgt": rr(f, 4, "u32", "fabsf(a.f32[i]) > fabsf(b.f32[i]) ? ~0u : 0u"),
        # estimates are computed exactly; fi then passes the estimate through
        "frest": r1(f, 4, "f32", "1.0f / a.f32[i]"),
        "frsqest": r1(f, 4, "f32", "1.0f / sqrtf(fabsf(a.f32[i]))"),
        "fi": "%s = %s;" % (R(rt), R(rb)),
        "cflts": r1(f, 4, "s32", "spu_f2s((double)a.f32[i] * %r)" % (2.0 ** (173 - f.i8))),
        "cfltu": r1(f, 4, "u32", "spu_f2u((double)a.f32[i] * %r)" % (2.0 ** (173 - f.i8))),
        "csflt": r1(f, 4, "f32", "(float)((double)a.s32[i] * %r)" % (2.0 ** (f.i8 - 155))),
        "cuflt": r1(f, 4, "f32", "(float)((double)a.u32[i] * %r)" % (2.0 ** (f.i8 - 155))),
        "fesd": "{ v128 a = %s, t; t.f64[1] = a.f32[3]; t.f64[0] = a.f32[1]; %s = t; }" % (R(ra), R(rt)),
        "frds": "{ v128 a = %s, t; memset(&t, 0, 16); t.f32[3] = (float)a.f64[1]; t.f32[1] = (float)a.f64[0]; %s = t; }" % (R(ra), R(rt)),
        # ---- double precision
        "dfa": rr(f, 2, "f64", "a.f64[i] + b.f64[i]"),
        "dfs": rr(f, 2, "f64", "a.f64[i] - b.f64[i]"),
        "dfm": rr(f, 2, "f64", "a.f64[i] * b.f64[i]"),
        "dfma": lanes(rt, 2, "f64", "a.f64[i] * b.f64[i] + c.f64[i]", ("a", "b", "c"), (ra, rb, rt)),
        "dfms": lanes(rt, 2, "f64", "a.f64[i] * b.f64[i] - c.f64[i]", ("a", "b", "c"), (ra, rb, rt)),
        "dfnms": lanes(rt, 2, "f64", "c.f64[i] - a.f64[i] * b.f64[i]", ("a", "b", "c"), (ra, rb, rt)),
        "dfnma": lanes(rt, 2, "f64", "-(a.f64[i] * b.f64[i] + c.f64[i])", ("a", "b", "c"), (ra, rb, rt)),
        "dfceq": rr(f, 2, "u64", "a.f64[i] == b.f64[i] ? ~0ull : 0ull"),
        "dfcgt": rr(f, 2, "u64", "a.f64[i] > b.f64[i] ? ~0ull : 0ull"),
        "dfcmeq": rr(f, 2, "u64", "fabs(a.f64[i]) == fabs(b.f64[i]) ? ~0ull : 0ull"),
        "dfcmgt": rr(f, 2, "u64", "fabs(a.f64[i]) > fabs(b.f64[i]) ? ~0ull : 0ull"),
    }
    if name == "dftsv":
        return "spu_bad(s, B + 0x%x, 0x%08x);" % (a, f.w)
    return m[name]


BRANCHES = {"br", "bra", "brsl", "brasl", "brz", "brnz", "brhz", "brhnz"}


class Image:
    def __init__(self, path):
        d = open(path, "rb").read()
        self.entry = struct.unpack_from(">I", d, 0x18)[0]
        phoff = struct.unpack_from(">I", d, 0x1C)[0]
        n = struct.unpack_from(">H", d, 0x2C)[0]
        self.segs = []
        self.text = None
        for i in range(n):
            t, off, va, pa, fsz, msz, fl, al = struct.unpack_from(">8I", d, phoff + 32 * i)
            if t != 1:
                continue
            self.segs.append((va, d[off:off + fsz], msz))
            if fl & 1:
                self.text = (va, va + fsz, d[off:off + fsz])

    def word(self, va):
        lo, hi, b = self.text
        return struct.unpack_from(">I", b, va - lo)[0]


def external_targets(path):
    """Branch targets outside the image itself (parts of one program linked separately call each other directly)."""
    img = Image(path)
    lo, hi, _ = img.text
    out = set()
    for a in range(lo, hi, 4):
        w = img.word(a)
        if decode(w) in ("br", "brsl", "brz", "brnz", "brhz", "brhnz"):
            t = (a + F(w).si16 * 4) & 0x3FFFC
            if not lo <= t < hi:
                out.add(t)
    return out


def gen_image(name, path, extra=()):
    img = Image(path)
    lo, hi, _ = img.text
    labels = {img.entry} | set(extra)
    entries = {img.entry} | set(extra)
    insns = {}
    for a in range(lo, hi, 4):
        w = img.word(a)
        op = decode(w)
        insns[a] = (w, op)
        if op is None:
            continue
        f = F(w)
        if op in ("br", "brsl", "brz", "brnz", "brhz", "brhnz"):
            t = (a + f.si16 * 4) & 0x3FFFC
            if lo <= t < hi:
                labels.add(t)
            if op == "brsl":
                labels.add(a + 4); entries.add(a + 4)
                if lo <= t < hi:
                    entries.add(t)
        if op in ("bra", "brasl"):
            t = (f.i16 << 2) & 0x3FFFC
            if lo <= t < hi:
                labels.add(t); entries.add(t)
            if op == "brasl":
                labels.add(a + 4); entries.add(a + 4)
        if op in ("bisl", "bisled"):
            labels.add(a + 4); entries.add(a + 4)
        if name.startswith("j") and op == "bi" and f.ra:     # jump into an unrolled loop (memset / memcpy in SPURS jobs)
            near = range(a + 4, min(a + 4 * 48, hi), 4)
            labels.update(near); entries.update(near)
        if op == "ila" and lo <= f.i18 < hi and not f.i18 & 3:
            labels.add(f.i18); entries.add(f.i18)
    # code addresses stored as data (jump tables, function pointer tables)
    for va, b, msz in img.segs:
        for o in range(0, len(b) - 3, 4):
            v = struct.unpack_from(">I", b, o)[0]
            if lo <= v < hi and not v & 3 and insns.get(v, (0, None))[1] is not None:
                labels.add(v); entries.add(v)
    if name.startswith("j"):                # position-independent code: switch tables hold offsets from the table itself
        for a, (w, op) in insns.items():
            t = F(w).i18 if op == "ila" else 0
            if not lo < t < hi or t & 3:
                continue
            found = []
            for o in range(t, hi, 4):
                v = (o and img.word(o))
                v = t + (v - (1 << 32) if v >> 31 else v)
                if not lo <= v < hi or v & 3 or insns[v][1] is None:
                    break
                found.append(v)
            if len(found) >= 2:
                labels.update(found); entries.update(found)
    labels = {a for a in labels if lo <= a < hi}
    entries = {a for a in entries if lo <= a < hi}
    out = ['#include "spu.h"', "", "void spu_img_%s(SPUContext *restrict s) {" % name,
           "  const u32 B = s->base;", "  u32 pc = s->pc;", "dispatch:", "  switch (pc - B) {"]
    for e in sorted(entries):
        out.append("  case 0x%x: goto L_%05x;" % (e, e))
    out.append("  default: s->pc = pc; return;")
    out.append("  }")
    nunk = 0
    for a in range(lo, hi, 4):
        w, op = insns[a]
        if a in labels:
            out.append("L_%05x:" % a)
        if op is None:
            out.append("  spu_bad(s, B + 0x%x, 0x%08x); return;" % (a, w))
            nunk += 1
            continue
        c = emit(op, F(w), a, labels, lo, hi)
        if c:
            out.append("  " + c)
    out.append("  s->pc = B + 0x%x; return;" % hi)  # ran off the end of the text
    out.append("}")
    return "\n".join(out) + "\n", dict(insns=(hi - lo) // 4, entries=len(entries), undecoded=nunk, entry=img.entry, lo=lo, hi=hi)


def main():
    outdir = sys.argv[1]
    os.makedirs(outdir, exist_ok=True)
    table = []
    for arg in sys.argv[2:]:
        name, path = arg.split("=", 1)
        extra = set()
        if name.startswith("jq"):    # libspurs_jq's policy module and its start-up part
            for other in sys.argv[2:]:
                n, p = other.split("=", 1)
                if n != name and n.startswith("jq"):
                    extra |= external_targets(p)
        src, st = gen_image(name, path, extra)
        open(os.path.join(outdir, "spu_%s.c" % name), "w", newline="\n").write(src)
        print("%s: %d insns, %d entries, %d undecoded, text 0x%x-0x%x entry 0x%x" % (name, st["insns"], st["entries"], st["undecoded"], st["lo"], st["hi"], st["entry"]))
        # image identity: text bytes for the runtime to match against local store contents
        img = Image(path)
        table.append((name, img))
    with open(os.path.join(outdir, "spu_images.c"), "w", newline="\n") as f:
        f.write('#include "spu.h"\n#include "spu_rt.h"\n\n')
        for name, img in table:
            f.write("void spu_img_%s(SPUContext *restrict s);\n" % name)
            lo, hi, b = img.text
            f.write("static const u8 text_%s[] = {%s};\n" % (name, ",".join(str(x) for x in b)))
        f.write("\nconst SPUImage spu_images[] = {\n")
        for name, img in table:
            lo, hi, b = img.text
            f.write('  {"%s", 0x%x, 0x%x, 0x%x, text_%s, spu_img_%s},\n' % (name, lo, hi, img.entry, name, name))
        f.write("};\nconst int spu_image_count = %d;\n" % len(table))



def disasm(w, a):
    op = decode(w)
    if op is None:
        return ".long 0x%08x" % w
    f = F(w)
    magn = next(m for m, v, n in OPS if n == op)
    if op in ("br", "brsl", "brz", "brnz", "brhz", "brhnz", "lqr", "stqr"):
        return "%s r%d, 0x%x" % (op, f.rt, (a + f.si16 * 4) & 0x3FFFC)
    if op in ("bra", "brasl", "lqa", "stqa"):
        return "%s r%d, 0x%x" % (op, f.rt, (f.i16 << 2) & 0x3FFFC)
    if op in ("selb", "shufb", "mpya", "fma", "fms", "fnms"):
        return "%s r%d, r%d, r%d, r%d" % (op, f.rt4, f.ra, f.rb, f.rc)
    if op in ("rdch", "rchcnt"):
        return "%s r%d, ch%d" % (op, f.rt, f.ra)
    if op == "wrch":
        return "wrch ch%d, r%d" % (f.ra, f.rt)
    if op in ("stop", "stopd"):
        return "%s 0x%x" % (op, w & 0x3FFF)
    if magn == 2:
        return "%s r%d, 0x%x" % (op, f.rt, f.i16)
    if magn == 3:
        return "%s r%d, r%d, %d" % (op, f.rt, f.ra, f.si10 * (16 if op in ("lqd", "stqd") else 1))
    if magn == 4:
        return "%s r%d, 0x%x" % (op, f.rt, f.i18)
    if magn == 1:
        return "%s r%d, r%d, %d" % (op, f.rt, f.ra, f.i8)
    if op.endswith("i") and op not in ("bi", "bisl", "iret", "bisled", "biz", "binz", "bihz", "bihnz", "fi", "nor", "rotqbii") or op in ("rotqbii", "cbd", "chd", "cwd", "cdd"):
        return "%s r%d, r%d, %d" % (op, f.rt, f.ra, f.si7)
    return "%s r%d, r%d, r%d" % (op, f.rt, f.ra, f.rb)


def dis_main(path, start, count):
    img = Image(path)
    for a in range(start, start + 4 * count, 4):
        w = img.word(a)
        print("%05x: %08x  %s" % (a, w, disasm(w, a)))


if __name__ == "__main__":
    if len(sys.argv) > 1 and sys.argv[1] == "--dis":
        dis_main(sys.argv[2], int(sys.argv[3], 16), int(sys.argv[4]))
    else:
        main()
