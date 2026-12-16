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
    return "r[%d]" % n


def W(n):      # preferred slot
    return "r[%d][3]" % n


def scalar(rt, n, view, expr, srcs, regs, cast=""):
    """t.view[i] = expr for i < n with the listed registers as v128 a, b, c (rare operations: no vector form written)."""
    decl = ", ".join("%s = v_of(%s)" % (nm, R(r)) for nm, r in zip(srcs, regs))
    body = "%s(%s)" % (cast, expr) if cast else expr
    return "{ v128 %s, t; for (int i = 0; i < %d; i++) t.%s[i] = %s; %s = q_of(t); }" % (decl, n, view, body, R(rt))


def emit(name, f, a, labels, text_lo, text_hi):
    """C for one instruction at image address a (s->base is added at run time)."""
    rt, ra, rb = f.rt, f.ra, f.rb
    si10, i7 = f.si10, f.i7

    def jump(t):
        t &= 0x3FFFC
        if t in labels:
            return "goto L_%05x;" % t
        return "{ pc = B + 0x%x; goto out; }" % t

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
        "stop": "{ SYNC; if (spu_stop(s, 0x%x, B + 0x%x)) return; RELOAD; }" % (f.w & 0x3FFF, a + 4),
        "stopd": "{ SYNC; if (spu_stop(s, 0x3FFF, B + 0x%x)) return; RELOAD; }" % (a + 4),
        "mfspr": "%s = q_pref(0);" % R(rt),
        "fscrrd": "%s = q_w(0);" % R(rt),
        "rdch": "%s = q_pref(spu_rdch(s, %d));" % (R(rt), ra),
        "rchcnt": "%s = q_pref(spu_rchcnt(s, %d));" % (R(rt), ra),
        "wrch": "spu_wrch(s, %d, %s[3]);" % (ra, R(rt)),
        "br": jump(a + f.si16 * 4),
        "bra": jump_abs(f.i16 << 2),
        "brsl": "%s = q_pref(B + 0x%x); %s" % (R(rt), a + 4, jump(a + f.si16 * 4)),
        "brasl": "%s = q_pref(B + 0x%x); %s" % (R(rt), a + 4, jump_abs(f.i16 << 2)),
        "brz": "if (%s[3] == 0) %s" % (R(rt), jump(a + f.si16 * 4)),
        "brnz": "if (%s[3] != 0) %s" % (R(rt), jump(a + f.si16 * 4)),
        "brhz": "if ((u16)%s[3] == 0) %s" % (R(rt), jump(a + f.si16 * 4)),
        "brhnz": "if ((u16)%s[3] != 0) %s" % (R(rt), jump(a + f.si16 * 4)),
        "bi": ind("%s[3]" % R(ra)),
        "bisled": ind("%s[3]" % R(ra)),
        "iret": ind("s->srr0"),
        "bisl": "{ u32 t_ = %s[3]; %s = q_pref(B + 0x%x); %s }" % (R(ra), R(rt), a + 4, ind("t_")),
        "biz": "if (%s[3] == 0) %s" % (R(rt), ind("%s[3]" % R(ra))),
        "binz": "if (%s[3] != 0) %s" % (R(rt), ind("%s[3]" % R(ra))),
        "bihz": "if ((u16)%s[3] == 0) %s" % (R(rt), ind("%s[3]" % R(ra))),
        "bihnz": "if ((u16)%s[3] != 0) %s" % (R(rt), ind("%s[3]" % R(ra))),
        "heq": "if (%s[3] == %s[3]) { SYNC; spu_halt(s, B + 0x%x); }" % (R(ra), R(rb), a),
        "hgt": "if ((s32)%s[3] > (s32)%s[3]) { SYNC; spu_halt(s, B + 0x%x); }" % (R(ra), R(rb), a),
        "hlgt": "if (%s[3] > %s[3]) { SYNC; spu_halt(s, B + 0x%x); }" % (R(ra), R(rb), a),
        "heqi": "if ((s32)%s[3] == %d) { SYNC; spu_halt(s, B + 0x%x); }" % (R(ra), si10, a),
        "hgti": "if ((s32)%s[3] > %d) { SYNC; spu_halt(s, B + 0x%x); }" % (R(ra), si10, a),
        "hlgti": "if (%s[3] > 0x%xu) { SYNC; spu_halt(s, B + 0x%x); }" % (R(ra), u10, a),
        # ---- memory
        "lqd": "%s = q_ld(ls, %s + %d);" % (R(rt), W(ra), si10 * 16),
        "lqx": "%s = q_ld(ls, %s + %s);" % (R(rt), W(ra), W(rb)),
        "lqa": "%s = q_ld(ls, 0x%x);" % (R(rt), (f.i16 << 2) & 0x3FFF0),
        "lqr": "%s = q_ld(ls, B + 0x%x);" % (R(rt), (a + f.si16 * 4) & 0x3FFF0),
        "stqd": "q_st(ls, %s + %d, %s);" % (W(ra), si10 * 16, R(rt)),
        "stqx": "q_st(ls, %s + %s, %s);" % (W(ra), W(rb), R(rt)),
        "stqa": "q_st(ls, 0x%x, %s);" % ((f.i16 << 2) & 0x3FFF0, R(rt)),
        "stqr": "q_st(ls, B + 0x%x, %s);" % ((a + f.si16 * 4) & 0x3FFF0, R(rt)),
    }
    for size, c in ((1, "b"), (2, "h"), (4, "w"), (8, "d")):
        m["c%sd" % c] = "%s = q_gen_ctrl(%d, %s + %d);" % (R(rt), size, W(ra), i7)
        m["c%sx" % c] = "%s = q_gen_ctrl(%d, %s + %s);" % (R(rt), size, W(ra), W(rb))
    A, Bq, C, T = R(ra), R(rb), R(f.rc), R(rt)
    hs = sext(h10, 16)
    bs = sext(b10, 8)

    def q(expr, dst=rt):
        return "%s = (vq)(%s);" % (R(dst), expr)

    def v(t, reg):
        return "(%s)%s" % (t, reg)

    def imm_sh(view, op, n, width, arith=False):
        """immediate shift; counts at or over the lane width give 0 (or the sign)"""
        if n >= width:
            if not arith:
                return "%s = q_w(0);" % T
            n = width - 1
        return q("(%s)%s %s %d" % (view, A, op, n))

    def bytes_imm(idx):   # idx[i]: source byte or None for 0
        if idx == list(range(16)):
            return "%s = %s;" % (T, A)
        return q("__builtin_shufflevector((vu8)%s, (vu8)q_w(0), %s)" % (A, ", ".join(str(16 if x is None else x) for x in idx)))

    F32 = "vf32"
    sc = "%sf" % float.hex(2.0 ** (173 - f.i8)) if name in ("cflts", "cfltu") else "%sf" % float.hex(2.0 ** (f.i8 - 155)) if name in ("csflt", "cuflt") else ""
    if name == "fsmbi":
        mask = [(f.i16 >> i) & 1 for i in range(16)]
        lo64, hi64 = (sum(0xFF << (8 * i) for i in range(8) if mask[i + o]) for o in (0, 8))
        return "%s = (vq)(vu64){0x%xull, 0x%xull};" % (T, lo64, hi64)
    rl = i7 & 31
    n = (-i7) & 31
    m.update({
        # ---- constants
        "il": "%s = q_w(0x%xu);" % (T, f.si16 & 0xFFFFFFFF),
        "ilhu": "%s = q_w(0x%xu);" % (T, f.i16 << 16),
        "ilh": "%s = q_w(0x%xu);" % (T, f.i16 | (f.i16 << 16)),
        "ila": "%s = q_w(0x%xu);" % (T, f.i18),
        "iohl": "%s |= 0x%xu;" % (T, f.i16),
        # ---- integer
        "a": q("%s + %s" % (A, Bq)),
        "sf": q("%s - %s" % (Bq, A)),
        "ah": q("(vu16)%s + (vu16)%s" % (A, Bq)),
        "sfh": q("(vu16)%s - (vu16)%s" % (Bq, A)),
        "ai": q("%s + 0x%xu" % (A, u10)),
        "ahi": q("(vu16)%s + (vu16)q_h(0x%x)" % (A, h10)),
        "sfi": q("0x%xu - %s" % (u10, A)),
        "sfhi": q("(vu16)q_h(0x%x) - (vu16)%s" % (h10, A)),
        "cg": q("(vq)(%s + %s < %s) & 1" % (A, Bq, A)),
        "bg": q("(vq)(%s <= %s) & 1" % (A, Bq)),
        "addx": q("%s + %s + (%s & 1)" % (A, Bq, T)),
        "sfx": q("%s + ~%s + (%s & 1)" % (Bq, A, T)),
        "cgx": "{ vq x = %s + %s, y = x + (%s & 1); %s = ((vq)(x < %s) | (vq)(y < x)) & 1; }" % (A, Bq, T, T, A),
        "bgx": q("((vq)(%s > %s) | ((vq)(%s == %s) & %s)) & 1" % (Bq, A, Bq, A, T)),
        "and": q("%s & %s" % (A, Bq)),
        "or": q("%s | %s" % (A, Bq)) if ra != rb else "%s = %s;" % (T, A),
        "xor": q("%s ^ %s" % (A, Bq)),
        "nand": q("~(%s & %s)" % (A, Bq)),
        "nor": q("~(%s | %s)" % (A, Bq)),
        "andc": q("%s & ~%s" % (A, Bq)),
        "orc": q("%s | ~%s" % (A, Bq)),
        "eqv": q("~(%s ^ %s)" % (A, Bq)),
        "andi": q("%s & 0x%xu" % (A, u10)),
        "ori": q("%s | 0x%xu" % (A, u10)) if u10 else "%s = %s;" % (T, A),
        "xori": q("%s ^ 0x%xu" % (A, u10)),
        "andhi": q("%s & q_h(0x%x)" % (A, h10)),
        "orhi": q("%s | q_h(0x%x)" % (A, h10)),
        "xorhi": q("%s ^ q_h(0x%x)" % (A, h10)),
        "andbi": q("%s & q_b(0x%x)" % (A, b10)),
        "orbi": q("%s | q_b(0x%x)" % (A, b10)),
        "xorbi": q("%s ^ q_b(0x%x)" % (A, b10)),
        "selb": q("(%s & ~%s) | (%s & %s)" % (A, C, Bq, C), f.rt4),
        "shufb": "%s = q_shufb(%s, %s, %s);" % (R(f.rt4), A, Bq, C),
        # ---- compares
        "ceq": q("%s == %s" % (A, Bq)),
        "ceqh": q("(vu16)%s == (vu16)%s" % (A, Bq)),
        "ceqb": q("(vu8)%s == (vu8)%s" % (A, Bq)),
        "cgt": q("(vs32)%s > (vs32)%s" % (A, Bq)),
        "cgth": q("(vs16)%s > (vs16)%s" % (A, Bq)),
        "cgtb": q("(vs8)%s > (vs8)%s" % (A, Bq)),
        "clgt": q("%s > %s" % (A, Bq)),
        "clgth": q("(vu16)%s > (vu16)%s" % (A, Bq)),
        "clgtb": q("(vu8)%s > (vu8)%s" % (A, Bq)),
        "ceqi": q("%s == 0x%xu" % (A, u10)),
        "ceqhi": q("(vu16)%s == (vu16)q_h(0x%x)" % (A, h10)),
        "ceqbi": q("(vu8)%s == (vu8)q_b(0x%x)" % (A, b10)),
        "cgti": q("(vs32)%s > %d" % (A, si10)),
        "cgthi": q("(vs16)%s > (vs16)q_h(0x%x)" % (A, h10)),
        "cgtbi": q("(vs8)%s > (vs8)q_b(0x%x)" % (A, b10)),
        "clgti": q("%s > 0x%xu" % (A, u10)),
        "clgthi": q("(vu16)%s > (vu16)q_h(0x%x)" % (A, h10)),
        "clgtbi": q("(vu8)%s > (vu8)q_b(0x%x)" % (A, b10)),
        # ---- shifts and rotates
        "rot": "%s = q_rotw(%s, %s);" % (T, A, Bq),
        "rotm": "%s = q_shrw(%s, -%s);" % (T, A, Bq),
        "rotma": "%s = q_sraw(%s, -%s);" % (T, A, Bq),
        "shl": "%s = q_shlw(%s, %s);" % (T, A, Bq),
        "roth": "%s = q_roth(%s, %s);" % (T, A, Bq),
        "rothm": "%s = q_shrh(%s, (vq)-(vu16)%s);" % (T, A, Bq),
        "rotmah": "%s = q_srah(%s, (vq)-(vu16)%s);" % (T, A, Bq),
        "shlh": "%s = q_shlh(%s, %s);" % (T, A, Bq),
        "roti": q("%s << %d | %s >> %d" % (A, rl, A, 32 - rl)) if rl else "%s = %s;" % (T, A),
        "rotmi": imm_sh("vq", ">>", (-i7) & 63, 32),
        "rotmai": imm_sh("vs32", ">>", (-i7) & 63, 32, True),
        "shli": imm_sh("vq", "<<", i7 & 63, 32),
        "rothi": q("(vu16)%s << %d | (vu16)%s >> %d" % (A, i7 & 15, A, 16 - (i7 & 15))) if i7 & 15 else "%s = %s;" % (T, A),
        "rothmi": imm_sh("vu16", ">>", n, 16),
        "rotmahi": imm_sh("vs16", ">>", n, 16, True),
        "shlhi": imm_sh("vu16", "<<", i7 & 31, 16),
        "rotqby": "%s = q_rotqby(%s, %s);" % (T, A, W(rb)),
        "rotqbybi": "%s = q_rotqby(%s, %s >> 3);" % (T, A, W(rb)),
        "rotqbyi": bytes_imm([(i - i7) & 15 for i in range(16)]),
        "rotqmby": "%s = q_rotqmby(%s, (0 - %s) & 31);" % (T, A, W(rb)),
        "rotqmbybi": "%s = q_rotqmby(%s, (0 - (%s >> 3)) & 31);" % (T, A, W(rb)),
        "rotqmbyi": bytes_imm([i + n if i + n < 16 else None for i in range(16)]),
        "shlqby": "%s = q_shlqby(%s, %s & 31);" % (T, A, W(rb)),
        "shlqbybi": "%s = q_shlqby(%s, (%s >> 3) & 31);" % (T, A, W(rb)),
        "shlqbyi": bytes_imm([i - rl if i >= rl else None for i in range(16)]),
        "rotqbi": "%s = q_rotqbi(%s, %s);" % (T, A, W(rb)),
        "rotqbii": "%s = q_rotqbi(%s, %d);" % (T, A, i7 & 7),
        "rotqmbi": "%s = q_rotqmbi(%s, 0 - %s);" % (T, A, W(rb)),
        "rotqmbii": "%s = q_rotqmbi(%s, %d);" % (T, A, (-i7) & 7),
        "shlqbi": "%s = q_shlqbi(%s, %s);" % (T, A, W(rb)),
        "shlqbii": "%s = q_shlqbi(%s, %d);" % (T, A, i7 & 7),
        # ---- misc integer
        "clz": scalar(rt, 4, "u32", "a.u32[i] ? (u32)__builtin_clz(a.u32[i]) : 32u", "a", (ra,)),
        "cntb": scalar(rt, 16, "u8", "__builtin_popcount(a.u8[i])", "a", (ra,), "(u8)"),
        "absdb": scalar(rt, 16, "u8", "a.u8[i] > b.u8[i] ? a.u8[i] - b.u8[i] : b.u8[i] - a.u8[i]", "ab", (ra, rb), "(u8)"),
        "avgb": scalar(rt, 16, "u8", "(a.u8[i] + b.u8[i] + 1) >> 1", "ab", (ra, rb), "(u8)"),
        "sumb": "{ v128 a = v_of(%s), b = v_of(%s), t; for (int i = 0; i < 4; i++) { t.u16[2*i+1] = b.u8[4*i] + b.u8[4*i+1] + b.u8[4*i+2] + b.u8[4*i+3]; t.u16[2*i] = a.u8[4*i] + a.u8[4*i+1] + a.u8[4*i+2] + a.u8[4*i+3]; } %s = q_of(t); }" % (A, Bq, T),
        "xswd": q("(vs64)((vu64)%s << 32) >> 32" % A),
        "xshw": q("(vs32)(%s << 16) >> 16" % A),
        "xsbh": q("(vs16)((vu16)%s << 8) >> 8" % A),
        "gb": "%s = q_pref(q_gb(%s));" % (T, A),
        "gbh": "%s = q_pref(q_gbh(%s));" % (T, A),
        "gbb": "%s = q_pref(q_gbb(%s));" % (T, A),
        "fsm": "%s = q_fsm(%s);" % (T, W(ra)),
        "fsmh": "%s = q_fsmh(%s);" % (T, W(ra)),
        "fsmb": "%s = q_fsmb(%s);" % (T, W(ra)),
        "orx": "%s = q_orx(%s);" % (T, A),
        # ---- multiplies (16 x 16 on halfwords of each word)
        "mpy": q("q_lo(%s) * q_lo(%s)" % (A, Bq)),
        "mpyu": q("(%s & 0xFFFF) * (%s & 0xFFFF)" % (A, Bq)),
        "mpyh": q("((%s >> 16) * %s) << 16" % (A, Bq)),
        "mpys": q("(q_lo(%s) * q_lo(%s)) >> 16" % (A, Bq)),
        "mpyhh": q("q_hi(%s) * q_hi(%s)" % (A, Bq)),
        "mpyhhu": q("(%s >> 16) * (%s >> 16)" % (A, Bq)),
        "mpyhha": q("(vs32)%s + q_hi(%s) * q_hi(%s)" % (T, A, Bq)),
        "mpyhhau": q("%s + (%s >> 16) * (%s >> 16)" % (T, A, Bq)),
        "mpyi": q("q_lo(%s) * %d" % (A, hs)),
        "mpyui": q("(%s & 0xFFFF) * 0x%xu" % (A, h10)),
        "mpya": q("q_lo(%s) * q_lo(%s) + (vs32)%s" % (A, Bq, C), f.rt4),
        # ---- single precision
        "fa": q("q_fadd(%s, %s)" % (A, Bq)),
        "fs": q("q_fsub(%s, %s)" % (A, Bq)),
        "fm": q("q_fmul(%s, %s)" % (A, Bq)),
        "fma": q("q_fmadd(%s, %s, %s)" % (A, Bq, C), f.rt4),
        "fms": q("q_fmadd(%s, %s, %s ^ Q_SGN)" % (A, Bq, C), f.rt4),
        "fnms": q("q_fmadd(%s ^ Q_SGN, %s, %s)" % (A, Bq, C), f.rt4),
        "fceq": q("q_feq(%s, %s)" % (A, Bq)),
        "fcgt": q("q_fgt(%s, %s)" % (A, Bq)),
        "fcmeq": q("q_abs(%s) == q_abs(%s)" % (A, Bq)),
        "fcmgt": q("(vs32)q_abs(%s) > (vs32)q_abs(%s)" % (A, Bq)),
        # estimates are computed exactly; fi then passes the estimate through
        "frest": "%s = q_frest(%s);" % (T, A),
        "frsqest": "%s = q_frsqest(%s);" % (T, A),
        "fi": "%s = %s;" % (T, Bq),
        "cflts": "%s = q_f2s(%s, %s);" % (T, A, sc),
        "cfltu": "%s = q_f2u(%s, %s);" % (T, A, sc),
        "csflt": q("__builtin_convertvector((vs32)%s, vf32) * %s" % (A, sc)),
        "cuflt": q("__builtin_convertvector(%s, vf32) * %s" % (A, sc)),
        "fesd": "%s = q_fesd(%s);" % (T, A),
        "frds": "{ vf64 a = (vf64)%s; %s = (vq)(vf32){0, (float)a[0], 0, (float)a[1]}; }" % (A, T),
        # ---- double precision
        "dfa": q("(vf64)%s + (vf64)%s" % (A, Bq)),
        "dfs": q("(vf64)%s - (vf64)%s" % (A, Bq)),
        "dfm": q("(vf64)%s * (vf64)%s" % (A, Bq)),
        "dfma": q("(vf64)%s * (vf64)%s + (vf64)%s" % (A, Bq, T)),
        "dfms": q("(vf64)%s * (vf64)%s - (vf64)%s" % (A, Bq, T)),
        "dfnms": q("(vf64)%s - (vf64)%s * (vf64)%s" % (T, A, Bq)),
        "dfnma": q("-((vf64)%s * (vf64)%s + (vf64)%s)" % (A, Bq, T)),
        "dfceq": q("(vf64)%s == (vf64)%s" % (A, Bq)),
        "dfcgt": q("(vf64)%s > (vf64)%s" % (A, Bq)),
        "dfcmeq": scalar(rt, 2, "u64", "fabs(a.f64[i]) == fabs(b.f64[i]) ? ~0ull : 0ull", "ab", (ra, rb)),
        "dfcmgt": scalar(rt, 2, "u64", "fabs(a.f64[i]) > fabs(b.f64[i]) ? ~0ull : 0ull", "ab", (ra, rb)),
    })
    if name == "dftsv":
        return "{ SYNC; spu_bad(s, B + 0x%x, 0x%08x); }" % (a, f.w)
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
    out = ['#include "spu.h"', "#define SYNC memcpy(s->r, r, sizeof r)", "#define RELOAD memcpy(r, s->r, sizeof r)", "", "void spu_img_%s(SPUContext *restrict s) {" % name,
           "  const u32 B = s->base;", "  u8 *const ls = s->ls;", "  u32 pc = s->pc;", "  vq r[128];", "  RELOAD;",
           "dispatch:", "  switch (pc - B) {"]
    for e in sorted(entries):
        out.append("  case 0x%x: goto L_%05x;" % (e, e))
    out.append("  default: goto out;")
    out.append("  }")
    nunk = 0
    for a in range(lo, hi, 4):
        w, op = insns[a]
        if a in labels:
            out.append("L_%05x:" % a)
        if op is None:
            out.append("  SYNC; spu_bad(s, B + 0x%x, 0x%08x); return;" % (a, w))
            nunk += 1
            continue
        c = emit(op, F(w), a, labels, lo, hi)
        if c:
            out.append("  " + c)
    out.append("  pc = B + 0x%x;" % hi)  # ran off the end of the text
    # the index the compiler cannot know keeps r[] in memory (128 registers times thousands of labels is too much for SSA form)
    out += ["out:", "  SYNC;", "  s->probe = r[s->status & 127][0];", "  s->pc = pc;"]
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
