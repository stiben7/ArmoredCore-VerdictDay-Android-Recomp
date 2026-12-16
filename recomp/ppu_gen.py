#!/usr/bin/env python3
"""Static recompiler: Cell PPU (PPC64 BE + VMX + Cell extensions) ELF -> C.

Usage: python recomp/ppu_gen.py game/EBOOT.elf gen/ [--extra-starts file] [--only addr,...]

Every guest function becomes `void f_XXXXXXXX(PPUContext *c)`. A function is the closure of
code reachable from its start without crossing another function start (crossing one is a tail
call). bl -> direct C call, blr -> return, bctr -> resolved jump table or indirect tail call,
bctrl -> ppu_call(). See runtime/ppu.h for the guest model.
"""
import os
import struct
import sys
from collections import defaultdict, Counter

# ---------------------------------------------------------------- ELF image


class Image:
    def __init__(self, path):
        d = open(path, "rb").read()
        self.raw = d
        phoff = struct.unpack_from(">Q", d, 0x20)[0]
        phnum = struct.unpack_from(">H", d, 0x38)[0]
        self.entry = struct.unpack_from(">Q", d, 0x18)[0]
        self.segs = []
        for i in range(phnum):
            t, fl, off, va, pa, fsz, msz, al = struct.unpack_from(">IIQQQQQQ", d, phoff + i * 0x38)
            if t == 1 and fsz:
                self.segs.append((va, off, fsz, msz, fl))
        shoff = struct.unpack_from(">Q", d, 0x28)[0]
        shnum = struct.unpack_from(">H", d, 0x3c)[0]
        self.sections = []
        for i in range(shnum):
            name, typ, fl, addr, off, size = struct.unpack_from(">IIQQQQ", d, shoff + i * 0x40)
            self.sections.append((addr, size, fl, typ))
        # executable range = section(s) with SHF_EXECINSTR (0x4)
        ex = [(a, s) for (a, s, fl, t) in self.sections if fl & 4 and s and t == 1]
        self.text = (min(a for a, s in ex), max(a + s for a, s in ex))
        self.tocs = []

    def off(self, va):
        for (sva, off, fsz, msz, fl) in self.segs:
            if sva <= va < sva + fsz:
                return off + va - sva
        return None

    def u32(self, va):
        o = self.off(va)
        return None if o is None else struct.unpack_from(">I", self.raw, o)[0]

    def is_code(self, va):
        return self.text[0] <= va < self.text[1] and not va & 3


def sext(v, bits):
    m = 1 << (bits - 1)
    return (v & (m * 2 - 1) ^ m) - m


def mask64(mb, me):
    mb &= 63
    me &= 63
    if mb <= me:
        m = ((1 << (64 - mb)) - 1) & ~((1 << (63 - me)) - 1)
    else:
        m = ((1 << (64 - mb)) - 1) | ~((1 << (63 - me)) - 1)
    return m & 0xFFFFFFFFFFFFFFFF


# ---------------------------------------------------------------- control flow

def flow(addr, w):
    """Return (kind, target). kinds: normal, jump, cjump, call, ccall, ret, cret,
    callind_lr, jumpind, cjumpind, callind, getpc"""
    op = w >> 26
    if op == 18:
        t = sext(w & 0x3FFFFFC, 26) + (0 if w & 2 else addr)
        t &= 0xFFFFFFFF
        if w & 1:
            return ("getpc", t) if t == addr + 4 else ("call", t)
        return ("jump", t)
    if op == 16:
        t = sext(w & 0xFFFC, 16) + (0 if w & 2 else addr)
        t &= 0xFFFFFFFF
        bo = (w >> 21) & 31
        always = (bo & 0x14) == 0x14
        if w & 1:
            return ("getpc", t) if (always and t == addr + 4) else ("ccall", t)
        return ("jump", t) if always else ("cjump", t)
    if op == 19:
        xo = (w >> 1) & 0x3FF
        bo = (w >> 21) & 31
        always = (bo & 0x14) == 0x14
        if xo == 16:
            if w & 1:
                return ("callind_lr", None)
            return ("ret", None) if always else ("cret", None)
        if xo == 528:
            if w & 1:
                return ("callind", None)
            return ("jumpind", None) if always else ("cjumpind", None)
    return ("normal", None)


def cond_expr(bo, bi):
    parts = []
    pre = ""
    if not bo & 4:
        pre = "c->ctr--; "
        parts.append("c->ctr == 0" if bo & 2 else "c->ctr != 0")
    if not bo & 16:
        e = "(c->cr[%d] & %d)" % (bi >> 2, 8 >> (bi & 3))
        parts.append(e if bo & 8 else "!" + e)
    return pre, " && ".join(parts) if parts else "1"


# ---------------------------------------------------------------- jump tables

# op31 X-forms whose destination field is rA (logical, shifts, extends, cntlz)
X31_WRITES_RA = {28, 60, 124, 284, 316, 412, 444, 476, 24, 536, 792, 824, 922, 954, 986, 26, 58, 27, 539, 794, 826, 827}
# op31 X-forms that write no GPR (compares, stores, cache, sync, mtspr/mtcrf)
X31_NO_GPR = {0, 32, 151, 215, 407, 149, 183, 247, 439, 181, 150, 214, 231, 487, 199, 135, 167, 467, 144, 598, 854,
              278, 246, 86, 54, 1014, 982, 4, 68, 662, 918, 660, 663, 695, 727, 759, 983, 647, 679, 903, 935, 822}


def find_def(img, start, addr, reg, limit=24, through_calls=False):
    """Walk back from addr-4 to the instruction that writes `reg`.
    through_calls: reg is callee-saved (r14-r31), so calls do not change it; search back to `start`."""
    a = addr - 4
    while addr - a <= limit * 4 and (not through_calls or a >= start):
        w = img.u32(a)
        op = w >> 26
        rd = (w >> 21) & 31
        ra = (w >> 16) & 31
        kind, _ = flow(a, w)
        if kind != "normal":
            if kind in ("cjump", "jump") or through_calls:
                a -= 4
                continue
            return None, None
        writes = None
        if op in (14, 15, 32, 33, 34, 35, 40, 41, 42, 7, 58):
            writes = rd
        elif op in (20, 21, 23, 24, 25, 26, 27, 28, 29, 30):
            writes = ra
        elif op == 31:
            xo = (w >> 1) & 0x3FF
            if xo in X31_WRITES_RA:
                writes = ra
            elif xo not in X31_NO_GPR:
                writes = rd
        if writes == reg and through_calls and op == 58 and ra == 1:
            writes = None  # epilogue restore of a callee-saved register
        if writes == reg:
            return a, w
        a -= 4
    return None, None


def inline_table(img, bctr_addr):
    """Fallback for "lwzx rE; extsw; add rX; mtctr rX; bctr" with the relative table right behind the bctr (GCC's usual
    place): entries run until the first target behind the table or the first word that does not lead to code."""
    w = [img.u32(bctr_addr - 4 * k) for k in (4, 3, 2, 1)]
    if None in w or any(x >> 26 != 31 for x in w):
        return None
    if [(x >> 1) & 0x3FF for x in (w[0], w[1], w[3])] != [23, 986, 467] or (w[2] >> 1) & 0x1FF != 266:
        return None
    base = end = bctr_addr + 4
    end += 4 * 1024
    targets = []
    while base + 4 * len(targets) < end:
        e = img.u32(base + 4 * len(targets))
        t = (base + sext(e, 32)) & 0xFFFFFFFF if e is not None else 1
        if t & 3 or not img.is_code(t) or abs(t - bctr_addr) > 0x40000 or t == base:
            break
        targets.append(t)
        if t > base:
            end = min(end, t)
    return targets if len(targets) >= 2 else None


def resolve_table(img, fstart, bctr_addr, toc):
    a, b = match_table(img, fstart, bctr_addr, toc), inline_table(img, bctr_addr)
    return a + [t for t in b if t not in a] if a and b else a or b   # extra targets only add labels


def match_table(img, fstart, bctr_addr, toc):
    """Recognise the SDK GCC switch pattern. Returns list of targets or None."""
    a = bctr_addr - 4
    rx = None
    while bctr_addr - a <= 16:
        w = img.u32(a)
        if w >> 26 == 31 and (w >> 1) & 0x3FF == 467 and (((w >> 16) & 31) | (((w >> 11) & 31) << 5)) == 9:
            rx = (w >> 21) & 31
            break
        a -= 4
    if rx is None:
        return None
    mt_addr = a
    da, dw = find_def(img, fstart, mt_addr, rx)
    if dw is None:
        return None
    relative = False
    base_reg = None
    load_addr = load_w = None
    if dw >> 26 == 31 and (dw >> 1) & 0x1FF == 266:  # add rX, rA, rB
        ra, rb = (dw >> 16) & 31, (dw >> 11) & 31
        relative = True
        # one operand is the table base, the other the loaded (extsw'ed) entry
        for cand_base, cand_ent in ((rb, ra), (ra, rb)):
            ea_, ew = find_def(img, fstart, da, cand_ent)
            if ew is None:
                continue
            if ew >> 26 == 31 and (ew >> 1) & 0x3FF == 986:  # extsw
                ea_, ew = find_def(img, fstart, ea_, (ew >> 21) & 31)
                if ew is None:
                    continue
            if ew >> 26 == 31 and (ew >> 1) & 0x3FF == 23:  # lwzx
                base_reg, load_addr, load_w = cand_base, ea_, ew
                break
        if base_reg is None:
            return None
    elif dw >> 26 == 31 and (dw >> 1) & 0x3FF == 23:  # lwzx absolute
        load_addr, load_w = da, dw
    else:
        return None
    la, lb = (load_w >> 16) & 31, (load_w >> 11) & 31
    if base_reg is None:
        for b, i in ((la, lb), (lb, la)):
            ba, bw = find_def(img, fstart, load_addr, b)
            if bw is not None and ((bw >> 26 == 32 and (bw >> 16) & 31 == 2) or bw >> 26 == 14):
                base_reg, idx_reg = b, i
                break
        if base_reg is None:
            return None
    else:
        idx_reg = lb if la == base_reg else la
    # table base value
    ba, bw = find_def(img, fstart, load_addr, base_reg)
    if bw is None:
        return None
    if bw >> 26 == 32 and (bw >> 16) & 31 == 2:  # lwz rT, d(r2): TOC base unknown here, try each
        tbl = [img.u32((t + sext(bw & 0xFFFF, 16)) & 0xFFFFFFFF) for t in [toc] + [x for x in img.tocs if x != toc]]
    elif bw >> 26 == 32 and (bw >> 16) & 31 != 0:
        # lwz rT, d(rB) with rB = lwz rB, X(r2): table pointer stored in a data block the TOC points to
        rb = (bw >> 16) & 31
        pa, pw = find_def(img, fstart, ba, rb, limit=1024, through_calls=rb >= 14)
        if pw is None or pw >> 26 != 32 or (pw >> 16) & 31 != 2:
            return None
        tbl = []
        for t in [toc] + [x for x in img.tocs if x != toc]:
            p = img.u32((t + sext(pw & 0xFFFF, 16)) & 0xFFFFFFFF)
            if p is None:
                continue
            v = img.u32((p + sext(bw & 0xFFFF, 16)) & 0xFFFFFFFF)
            if v is not None:
                tbl.append(v)
    elif bw >> 26 == 14:  # addi rT, rS, lo  after lis
        lo = sext(bw & 0xFFFF, 16)
        ha, hw = find_def(img, fstart, ba, (bw >> 16) & 31)
        if hw is None or hw >> 26 != 15 or (hw >> 16) & 31 != 0:
            return None
        tbl = [((sext(hw & 0xFFFF, 16) << 16) + lo) & 0xFFFFFFFF]
    else:
        return None
    # index register: scaled copy of the switch value
    ia, iw = find_def(img, fstart, load_addr, idx_reg)
    if iw is None:
        return None
    src = (iw >> 21) & 31  # rS of rldic/rlwinm
    # copies of the index (clrldi/clrlwi/mr) also count as the compared register
    srcs = {src}
    sa, sw = find_def(img, fstart, ia, src)
    if sw is not None and (sw >> 26 in (21, 30) or (sw >> 26 == 31 and (sw >> 1) & 0x3FF == 444)):
        srcs.add((sw >> 21) & 31)
    count = None
    # 1) cmplwi crN, src, N shortly before (possibly before register saves)
    a = ia - 4
    while count is None and ia - a <= 160:
        w = img.u32(a)
        if w is None:
            break
        if w >> 26 == 10 and (w >> 16) & 31 in srcs:
            count = (w & 0xFFFF) + 1
        a -= 4
    # 2) the CR field tested by the nearest preceding bgt, and the cmplwi that set it
    if count is None:
        a = ia - 4
        crf = None
        while ia - a <= 160:
            w = img.u32(a)
            if w is None:
                break
            if crf is None and w >> 26 == 16 and (w >> 21) & 31 == 12 and ((w >> 16) & 3) == 1:
                crf = (w >> 18) & 7
            elif crf is not None and w >> 26 == 10 and (w >> 23) & 7 == crf:
                count = (w & 0xFFFF) + 1
                break
            a -= 4
    # The compare found above may belong to other code, so it is only a minimum: keep taking entries while they
    # point at code near the jump (a superset of targets only adds labels; a missing one is fatal at run time).
    need = count if count is not None else 2
    # 3) rlwinm rI, rS, 2, mb, me: the mask bounds the index
    limit = 512
    if iw >> 26 == 21:
        sh, mb, me = (iw >> 11) & 31, (iw >> 6) & 31, (iw >> 1) & 31
        m = mask64(mb + 32, me + 32) & 0xFFFFFFFF
        if sh == 2 and mb > 0 and m:
            limit = (m >> 2) + 1
    limit = max(limit, need)
    if need > 4096:
        return None
    for base in tbl:
        if base is None or base & 3 or img.off(base) is None:
            continue
        targets = []
        for k in range(limit):
            e = img.u32(base + 4 * k)
            if e is None:
                break
            t = (base + sext(e, 32)) & 0xFFFFFFFF if relative else e
            near = 0x40000 if k < need and count is not None else 0x8000
            if not img.is_code(t) or abs(t - bctr_addr) > near:
                break
            targets.append(t)
        if len(targets) >= need:
            return targets
    return None


# ---------------------------------------------------------------- function discovery

def discover(img, extra_starts=()):
    lo, hi = img.text
    n = (hi - lo) // 4
    o = img.off(lo)
    words = struct.unpack_from(">%dI" % n, img.raw, o)

    def word(a):
        return words[(a - lo) >> 2]

    entry_code = img.u32(img.entry)
    main_toc = img.u32(img.entry + 4)
    # descriptors are (code, toc) word pairs anywhere in data; the linker uses several TOC bases
    cand = Counter()
    pairs = []
    for (sva, off, fsz, msz, fl) in img.segs:
        if fl & 1:
            continue
        for o in range(off, off + fsz - 8, 4):
            code, toc = struct.unpack_from(">II", img.raw, o)
            if img.is_code(code) and not toc & 3 and (img.off(toc) is not None or toc == main_toc):
                cand[toc] += 1
                pairs.append((code, toc))
    tocs = {t for t, n in cand.items() if n >= 1000}
    tocs.add(main_toc)
    img.tocs = sorted(tocs)
    opd = {}
    for code, toc in pairs:
        if toc in tocs:
            opd.setdefault(code, toc)
    starts = set(opd)
    starts.add(entry_code)
    for i, w in enumerate(words):
        if w >> 26 == 18 and w & 1:
            a = lo + 4 * i
            k, t = flow(a, w)
            if k == "call" and img.is_code(t):
                starts.add(t)
    starts |= {s for s in extra_starts if img.is_code(s)}
    return starts, opd, main_toc, word


def build_function(img, word, start, starts, toc):
    """Return (insn addrs sorted, labels set, tables {bctr_addr: [targets]}, unresolved bctrs)."""
    seen = set()
    work = [start]
    labels = set()
    tables = {}
    unresolved = []
    lo, hi = img.text
    while work:
        a = work.pop()
        while True:
            if a in seen or not (lo <= a < hi):
                break
            if a != start and a in starts:
                break  # fell into another function: tail call, handled at emit time
            seen.add(a)
            w = word(a)
            k, t = flow(a, w)
            if k in ("jump", "cjump"):
                if img.is_code(t) and (t == start or t not in starts):
                    labels.add(t)
                    work.append(t)
                if k == "jump":
                    break
            elif k in ("ret", "jumpind"):
                if k == "jumpind":
                    tb = resolve_table(img, start, a, toc)
                    if tb:
                        tables[a] = tb
                        for x in tb:
                            if x == start or x not in starts:
                                labels.add(x)
                                work.append(x)
                    else:
                        unresolved.append(a)
                break
            elif w == 0 or (w >> 26) == 0:
                break  # padding / invalid
            a += 4
    return sorted(seen), labels, tables, unresolved


# ---------------------------------------------------------------- emitter

def R(n):
    return "c->r[%d]" % n


def RA0(n):
    return "0" if n == 0 else "c->r[%d]" % n


def F(n):
    return "c->f[%d]" % n


def V(n):
    return "c->v[%d]" % n


def cr0(expr="r"):
    return "c->cr[0] = cmp_s((s64)%s, 0, c->xer_so);" % expr


class Unimpl(Exception):
    pass


VEC_BIN = {
    # xo: (lanes, field, expr using a.X[i], b.X[i])
    10: (4, "f32", "a.f32[i] + b.f32[i]"),   # vaddfp
    74: (4, "f32", "a.f32[i] - b.f32[i]"),   # vsubfp
    1034: (4, "f32", "fmaxf(a.f32[i], b.f32[i])"),  # vmaxfp
    1098: (4, "f32", "fminf(a.f32[i], b.f32[i])"),  # vminfp
    0: (16, "u8", "a.u8[i] + b.u8[i]"), 64: (8, "u16", "a.u16[i] + b.u16[i]"), 128: (4, "u32", "a.u32[i] + b.u32[i]"),
    1024: (16, "u8", "a.u8[i] - b.u8[i]"), 1088: (8, "u16", "a.u16[i] - b.u16[i]"), 1152: (4, "u32", "a.u32[i] - b.u32[i]"),
    384: (4, "u32", "(u32)(((u64)a.u32[i] + b.u32[i]) >> 32)"),  # vaddcuw
    1408: (4, "u32", "a.u32[i] >= b.u32[i]"),  # vsubcuw
    2: (16, "u8", "a.u8[i] > b.u8[i] ? a.u8[i] : b.u8[i]"), 66: (8, "u16", "a.u16[i] > b.u16[i] ? a.u16[i] : b.u16[i]"),
    130: (4, "u32", "a.u32[i] > b.u32[i] ? a.u32[i] : b.u32[i]"),
    258: (16, "s8", "a.s8[i] > b.s8[i] ? a.s8[i] : b.s8[i]"), 322: (8, "s16", "a.s16[i] > b.s16[i] ? a.s16[i] : b.s16[i]"),
    386: (4, "s32", "a.s32[i] > b.s32[i] ? a.s32[i] : b.s32[i]"),
    514: (16, "u8", "a.u8[i] < b.u8[i] ? a.u8[i] : b.u8[i]"), 578: (8, "u16", "a.u16[i] < b.u16[i] ? a.u16[i] : b.u16[i]"),
    642: (4, "u32", "a.u32[i] < b.u32[i] ? a.u32[i] : b.u32[i]"),
    770: (16, "s8", "a.s8[i] < b.s8[i] ? a.s8[i] : b.s8[i]"), 834: (8, "s16", "a.s16[i] < b.s16[i] ? a.s16[i] : b.s16[i]"),
    898: (4, "s32", "a.s32[i] < b.s32[i] ? a.s32[i] : b.s32[i]"),
    1026: (16, "u8", "(u8)(((u32)a.u8[i] + b.u8[i] + 1) >> 1)"), 1090: (8, "u16", "(u16)(((u32)a.u16[i] + b.u16[i] + 1) >> 1)"),
    1154: (4, "u32", "(u32)(((u64)a.u32[i] + b.u32[i] + 1) >> 1)"),
    1282: (16, "s8", "(s8)(((s32)a.s8[i] + b.s8[i] + 1) >> 1)"), 1346: (8, "s16", "(s16)(((s32)a.s16[i] + b.s16[i] + 1) >> 1)"),
    1410: (4, "s32", "(s32)(((s64)a.s32[i] + b.s32[i] + 1) >> 1)"),
    4: (16, "u8", "(u8)((a.u8[i] << (b.u8[i] & 7)) | (a.u8[i] >> ((8 - (b.u8[i] & 7)) & 7)))"),
    68: (8, "u16", "(u16)((a.u16[i] << (b.u16[i] & 15)) | (a.u16[i] >> ((16 - (b.u16[i] & 15)) & 15)))"),
    132: (4, "u32", "(a.u32[i] << (b.u32[i] & 31)) | (a.u32[i] >> ((32 - (b.u32[i] & 31)) & 31))"),
    260: (16, "u8", "(u8)(a.u8[i] << (b.u8[i] & 7))"), 324: (8, "u16", "(u16)(a.u16[i] << (b.u16[i] & 15))"),
    388: (4, "u32", "a.u32[i] << (b.u32[i] & 31)"),
    516: (16, "u8", "a.u8[i] >> (b.u8[i] & 7)"), 580: (8, "u16", "a.u16[i] >> (b.u16[i] & 15)"),
    644: (4, "u32", "a.u32[i] >> (b.u32[i] & 31)"),
    772: (16, "s8", "a.s8[i] >> (b.u8[i] & 7)"), 836: (8, "s16", "a.s16[i] >> (b.u16[i] & 15)"),
    900: (4, "s32", "a.s32[i] >> (b.u32[i] & 31)"),
    1028: (2, "u64", "a.u64[i] & b.u64[i]"), 1092: (2, "u64", "a.u64[i] & ~b.u64[i]"),
    1156: (2, "u64", "a.u64[i] | b.u64[i]"), 1284: (2, "u64", "~(a.u64[i] | b.u64[i])"),
    1220: (2, "u64", "a.u64[i] ^ b.u64[i]"),
    # saturating adds/subs
    512: (16, "u8", "sat_u8((s32)a.u8[i] + b.u8[i])"), 576: (8, "u16", "sat_u16((s32)a.u16[i] + b.u16[i])"),
    640: (4, "u32", "sat_u32((s64)a.u32[i] + b.u32[i])"),
    768: (16, "s8", "sat_s8((s32)a.s8[i] + b.s8[i])"), 832: (8, "s16", "sat_s16((s32)a.s16[i] + b.s16[i])"),
    896: (4, "s32", "sat_s32((s64)a.s32[i] + b.s32[i])"),
    1536: (16, "u8", "sat_u8((s32)a.u8[i] - b.u8[i])"), 1600: (8, "u16", "sat_u16((s32)a.u16[i] - b.u16[i])"),
    1664: (4, "u32", "sat_u32((s64)a.u32[i] - b.u32[i])"),
    1792: (16, "s8", "sat_s8((s32)a.s8[i] - b.s8[i])"), 1856: (8, "s16", "sat_s16((s32)a.s16[i] - b.s16[i])"),
    1920: (4, "s32", "sat_s32((s64)a.s32[i] - b.s32[i])"),
}

VEC_UN_FP = {
    266: "1.0f / b.f32[i]",            # vrefp
    330: "1.0f / sqrtf(b.f32[i])",     # vrsqrtefp
    394: "exp2f(b.f32[i])",            # vexptefp
    458: "log2f(b.f32[i])",            # vlogefp
    522: "nearbyintf(b.f32[i])",       # vrfin
    586: "truncf(b.f32[i])",           # vrfiz
    650: "ceilf(b.f32[i])",            # vrfip
    714: "floorf(b.f32[i])",           # vrfim
}

VEC_CMP = {
    6: (16, "u8", "=="), 70: (8, "u16", "=="), 134: (4, "u32", "=="), 198: (4, "f32", "=="),
    454: (4, "f32", ">="), 518: (16, "u8", ">"), 582: (8, "u16", ">"), 646: (4, "u32", ">"),
    710: (4, "f32", ">"), 774: (16, "s8", ">"), 838: (8, "s16", ">"), 902: (4, "s32", ">"),
}


def emit_vmx(a, w):
    vd, va, vb, vc = (w >> 21) & 31, (w >> 16) & 31, (w >> 11) & 31, (w >> 6) & 31
    xo6 = w & 0x3F
    load = "v128 a = %s, b = %s, d;" % (V(va), V(vb))
    st = " %s = d; }" % V(vd)
    if 32 <= xo6 <= 47:
        cc = "v128 a = %s, b = %s, cc = %s, d;" % (V(va), V(vb), V(vc))
        if xo6 == 46:
            return "{ %s for (int i = 0; i < 4; i++) d.f32[i] = fmaf(a.f32[i], cc.f32[i], b.f32[i]);%s" % (cc, st)
        if xo6 == 47:
            return "{ %s for (int i = 0; i < 4; i++) d.f32[i] = -fmaf(a.f32[i], cc.f32[i], -b.f32[i]);%s" % (cc, st)
        if xo6 == 42:
            return "{ %s for (int i = 0; i < 2; i++) d.u64[i] = (a.u64[i] & ~cc.u64[i]) | (b.u64[i] & cc.u64[i]);%s" % (cc, st)
        if xo6 == 43:
            return "{ %s d = vperm(a, b, cc);%s" % (cc, st)
        if xo6 == 44:
            sh = (w >> 6) & 15
            return "{ %s for (int k = 0; k < 16; k++) VB(d, k) = k + %d < 16 ? VB(a, k + %d) : VB(b, k + %d - 16);%s" % (load, sh, sh, sh, st)
        if xo6 == 34:  # vmladduhm
            return "{ %s for (int i = 0; i < 8; i++) d.u16[i] = (u16)(a.u16[i] * cc.u16[i] + b.u16[i]);%s" % (cc, st)
        if xo6 == 32:  # vmhaddshs
            return "{ %s for (int i = 0; i < 8; i++) d.s16[i] = sat_s16(((s32)a.s16[i] * cc.s16[i] >> 15) + b.s16[i]);%s" % (cc, st)
        if xo6 == 33:  # vmhraddshs
            return "{ %s for (int i = 0; i < 8; i++) d.s16[i] = sat_s16((((s32)a.s16[i] * cc.s16[i] + 0x4000) >> 15) + b.s16[i]);%s" % (cc, st)
        if xo6 == 40:  # vmsumshm
            return "{ %s for (int i = 0; i < 4; i++) d.s32[i] = cc.s32[i] + (s32)a.s16[2*i] * b.s16[2*i] + (s32)a.s16[2*i+1] * b.s16[2*i+1];%s" % (cc, st)
        if xo6 == 38:  # vmsumuhm
            return "{ %s for (int i = 0; i < 4; i++) d.u32[i] = cc.u32[i] + (u32)a.u16[2*i] * b.u16[2*i] + (u32)a.u16[2*i+1] * b.u16[2*i+1];%s" % (cc, st)
        if xo6 == 36:  # vmsumubm
            return "{ %s for (int i = 0; i < 4; i++) { u32 s = cc.u32[i]; for (int k = 0; k < 4; k++) s += (u32)a.u8[4*i+k] * b.u8[4*i+k]; d.u32[i] = s; }%s" % (cc, st)
        raise Unimpl()
    xo11 = w & 0x7FF
    xo10 = w & 0x3FF
    if xo10 in VEC_CMP:
        n, fld, op = VEC_CMP[xo10]
        ones = {16: "0xFF", 8: "0xFFFF", 4: "0xFFFFFFFFu"}[n]
        res = "u32" if fld == "f32" else ("u8" if n == 16 else "u16" if n == 8 else "u32")
        s = "{ %s for (int i = 0; i < %d; i++) d.%s[i] = a.%s[i] %s b.%s[i] ? %s : 0;" % (load, n, res, fld, op, fld, ones)
        if w & 0x400:
            s += " { int all = 1, none = 1; for (int i = 0; i < 2; i++) { if (d.u64[i] != ~0ull) all = 0; if (d.u64[i]) none = 0; } c->cr[6] = (all ? 8 : 0) | (none ? 2 : 0); }"
        return s + st
    if xo10 == 966:  # vcmpbfp
        s = ("{ %s for (int i = 0; i < 4; i++) d.u32[i] = (a.f32[i] <= b.f32[i] ? 0 : 0x80000000u) | (a.f32[i] >= -b.f32[i] ? 0 : 0x40000000u);" % load)
        if w & 0x400:
            s += " c->cr[6] = (d.u64[0] | d.u64[1]) ? 0 : 2;"
        return s + st
    if xo11 in VEC_BIN:
        n, fld, ex = VEC_BIN[xo11]
        return "{ %s for (int i = 0; i < %d; i++) d.%s[i] = %s;%s" % (load, n, fld, ex, st)
    if xo11 in VEC_UN_FP:
        return "{ %s for (int i = 0; i < 4; i++) d.f32[i] = %s;%s" % (load, VEC_UN_FP[xo11], st)
    uimm = va
    simm = sext(va, 5)
    if xo11 == 778:  # vcfux
        return "{ %s for (int i = 0; i < 4; i++) d.f32[i] = (float)b.u32[i] * %rf;%s" % (load, 1.0 / (1 << uimm), st)
    if xo11 == 842:  # vcfsx
        return "{ %s for (int i = 0; i < 4; i++) d.f32[i] = (float)b.s32[i] * %rf;%s" % (load, 1.0 / (1 << uimm), st)
    if xo11 == 906:  # vctuxs
        return "{ %s for (int i = 0; i < 4; i++) d.u32[i] = cvt_f2u32_sat(b.f32[i] * %rf);%s" % (load, float(1 << uimm), st)
    if xo11 == 970:  # vctsxs
        return "{ %s for (int i = 0; i < 4; i++) d.s32[i] = cvt_f2s32_sat(b.f32[i] * %rf);%s" % (load, float(1 << uimm), st)
    if xo11 in (12, 76, 140, 268, 332, 396):  # merges
        size = {12: 1, 76: 2, 140: 4, 268: 1, 332: 2, 396: 4}[xo11]
        low = xo11 >= 268
        n = 16 // size
        M = {1: "VB", 2: "VH", 4: "VW"}[size]
        off = n // 2 if low else 0
        return "{ %s for (int i = 0; i < %d; i++) { %s(d, 2*i) = %s(a, i + %d); %s(d, 2*i+1) = %s(b, i + %d); }%s" % (
            load, n // 2, M, M, off, M, M, off, st)
    if xo11 == 524:
        return "{ %s for (int i = 0; i < 16; i++) d.u8[i] = VB(b, %d);%s" % (load, uimm & 15, st)
    if xo11 == 588:
        return "{ %s for (int i = 0; i < 8; i++) d.u16[i] = VH(b, %d);%s" % (load, uimm & 7, st)
    if xo11 == 652:
        return "{ %s for (int i = 0; i < 4; i++) d.u32[i] = VW(b, %d);%s" % (load, uimm & 3, st)
    if xo11 == 780:
        return "{ v128 d; for (int i = 0; i < 16; i++) d.s8[i] = %d; %s = d; }" % (simm, V(vd))
    if xo11 == 844:
        return "{ v128 d; for (int i = 0; i < 8; i++) d.s16[i] = %d; %s = d; }" % (simm, V(vd))
    if xo11 == 908:
        return "{ v128 d; for (int i = 0; i < 4; i++) d.s32[i] = %d; %s = d; }" % (simm, V(vd))
    if xo11 in (452, 708, 1036, 1100):  # vsl, vsr, vslo, vsro
        amt = "(VB(b, 15) & 7)" if xo11 in (452, 708) else "((VB(b, 15) >> 3) & 15) * 8"
        dirn = "<<" if xo11 in (452, 1036) else ">>"
        return "{ %s u128 x; memcpy(&x, &a, 16); unsigned n = %s; x = n >= 128 ? 0 : x %s n; memcpy(&d, &x, 16);%s" % (load, amt, dirn, st)
    # packs: d.H(i)=a.W(i) (i<4), d.H(4+i)=b.W(i)
    packs = {
        14: ("VB", "VH", 8, "(u8)%s"), 78: ("VH", "VW", 4, "(u16)%s"),
        142: ("VB", "VH", 8, "sat_u8(%s)"), 206: ("VH", "VW", 4, "sat_u16((s64)%s)"),
        270: ("VB", "VH", 8, "sat_u8((s16)%s)"), 334: ("VH", "VW", 4, "sat_u16((s32)%s)"),
        398: ("VB", "VH", 8, "sat_s8((s16)%s)"), 462: ("VH", "VW", 4, "sat_s16((s32)%s)"),
    }
    if xo11 in packs:
        Md, Ms, n, conv = packs[xo11]
        return "{ %s for (int i = 0; i < %d; i++) { %s(d, i) = %s; %s(d, i + %d) = %s; }%s" % (
            load, n, Md, conv % ("%s(a, i)" % Ms), Md, n, conv % ("%s(b, i)" % Ms), st)
    unpk = {526: ("VH", "VB", "s8", 0), 590: ("VW", "VH", "s16", 0), 654: ("VH", "VB", "s8", 8), 718: ("VW", "VH", "s16", 4)}
    if xo11 in unpk:
        Md, Ms, ty, off = unpk[xo11]
        n = 8 if Md == "VH" else 4
        return "{ %s for (int i = 0; i < %d; i++) %s(d, i) = (%s)(%s)%s(b, i + %d);%s" % (
            load, n, Md, "u16" if Md == "VH" else "u32", ty, Ms, off, st)
    muls = {8: ("VH", "VB", "u8", 1), 72: ("VW", "VH", "u16", 1), 264: ("VH", "VB", "s8", 1), 328: ("VW", "VH", "s16", 1),
            520: ("VH", "VB", "u8", 0), 584: ("VW", "VH", "u16", 0), 776: ("VH", "VB", "s8", 0), 840: ("VW", "VH", "s16", 0)}
    if xo11 in muls:
        Md, Ms, ty, odd = muls[xo11]
        n = 8 if Md == "VH" else 4
        return "{ %s for (int i = 0; i < %d; i++) %s(d, i) = (%s)((s64)(%s)%s(a, 2*i+%d) * (%s)%s(b, 2*i+%d));%s" % (
            load, n, Md, "u16" if Md == "VH" else "u32", ty, Ms, odd, ty, Ms, odd, st)
    if xo11 == 1928:  # vsumsws
        return "{ %s s64 s = (s32)VW(b, 3); for (int i = 0; i < 4; i++) s += (s32)VW(a, i); d.u64[0] = d.u64[1] = 0; VW(d, 3) = (u32)sat_s32(s);%s" % (load, st)
    if xo11 == 1540:  # mfvscr
        return "{ v128 d = {0}; VW(d, 3) = c->vscr; %s = d; }" % V(vd)
    if xo11 == 1604:  # mtvscr
        return "c->vscr = VW(%s, 3);" % V(vb)
    raise Unimpl()


SPR = {8: "c->lr", 9: "c->ctr", 256: "c->vrsave"}


def emit(img, a, w):
    """Translate one non-branch instruction."""
    op = w >> 26
    rd = (w >> 21) & 31
    ra = (w >> 16) & 31
    rb = (w >> 11) & 31
    rc = w & 1
    simm = sext(w & 0xFFFF, 16)
    uimm = w & 0xFFFF
    if op == 14:
        return "%s = %s + %d;" % (R(rd), R(ra), simm) if ra else "%s = %dll;" % (R(rd), simm)
    if op == 15:
        return "%s = %s + %dll;" % (R(rd), R(ra), simm << 16) if ra else "%s = %dll;" % (R(rd), simm << 16)
    if op == 7:
        return "%s = (u64)((s64)%s * %d);" % (R(rd), R(ra), simm)
    if op == 8:
        return "{ u64 x = %s; %s = (u64)%dll - x; c->xer_ca = (u128)(u64)~x + (u64)%dll + 1 > 0xFFFFFFFFFFFFFFFFull; }" % (R(ra), R(rd), simm, simm)
    if op in (12, 13):
        s = "{ u64 x = %s, r = x + (u64)%dll; c->xer_ca = r < x; %s = r;" % (R(ra), simm, R(rd))
        if op == 13:
            s += " " + cr0()
        return s + " }"
    if op == 10:
        crf = (w >> 23) & 7
        L = (w >> 21) & 1
        x = R(ra) if L else "(u32)%s" % R(ra)
        return "c->cr[%d] = cmp_u(%s, %du, c->xer_so);" % (crf, x, uimm)
    if op == 11:
        crf = (w >> 23) & 7
        L = (w >> 21) & 1
        x = "(s64)%s" % R(ra) if L else "(s32)%s" % R(ra)
        return "c->cr[%d] = cmp_s(%s, %d, c->xer_so);" % (crf, x, simm)
    if op in (24, 25, 26, 27):
        o = "|" if op in (24, 25) else "^"
        v = uimm << 16 if op in (25, 27) else uimm
        if op == 24 and rd == 0 and ra == 0 and uimm == 0:
            return ";"  # nop
        return "%s = %s %s 0x%xull;" % (R(ra), R(rd), o, v)
    if op in (28, 29):
        v = uimm << 16 if op == 29 else uimm
        return "{ u64 r = %s & 0x%xull; %s = r; %s }" % (R(rd), v, R(ra), cr0())
    if op in (20, 21, 23):
        mb, me = (w >> 6) & 31, (w >> 1) & 31
        m = mask64(mb + 32, me + 32)
        rot = "rotl32d(%s, %s)" % (R(rd), "%s & 31" % R(rb) if op == 23 else str(rb))
        if op == 20:
            s = "{ u64 r = (%s & 0x%xull) | (%s & 0x%xull); %s = r;" % (rot, m, R(ra), (~m) & 0xFFFFFFFFFFFFFFFF, R(ra))
        else:
            s = "{ u64 r = %s & 0x%xull; %s = r;" % (rot, m, R(ra))
        if rc:
            s += " " + cr0()
        return s + " }"
    if op == 30:
        sh = ((w >> 11) & 31) | ((w & 2) << 4)
        f = (w >> 5) & 0x3F
        mb = ((f & 1) << 5) | (f >> 1)
        xo = (w >> 2) & 7
        if xo == 0:
            e = "rotl64(%s, %d) & 0x%xull" % (R(rd), sh, mask64(mb, 63))
        elif xo == 1:
            e = "rotl64(%s, %d) & 0x%xull" % (R(rd), sh, mask64(0, mb))
        elif xo == 2:
            e = "rotl64(%s, %d) & 0x%xull" % (R(rd), sh, mask64(mb, 63 - sh))
        elif xo == 3:
            m = mask64(mb, 63 - sh)
            e = "(rotl64(%s, %d) & 0x%xull) | (%s & 0x%xull)" % (R(rd), sh, m, R(ra), (~m) & 0xFFFFFFFFFFFFFFFF)
        else:
            xo4 = (w >> 1) & 15
            if xo4 == 8:
                e = "rotl64(%s, %s & 63) & 0x%xull" % (R(rd), R(rb), mask64(mb, 63))
            elif xo4 == 9:
                e = "rotl64(%s, %s & 63) & 0x%xull" % (R(rd), R(rb), mask64(0, mb))
            else:
                raise Unimpl()
        s = "{ u64 r = %s; %s = r;" % (e, R(ra))
        if rc:
            s += " " + cr0()
        return s + " }"
    # ---- loads / stores (D form)
    ea = "%s + %d" % (R(ra), simm) if ra else "(u64)%d" % simm
    LD = {32: ("rd32", "(u64)"), 34: ("rd8", "(u64)"), 40: ("rd16", "(u64)"), 42: ("rd16", "(u64)(s64)(s16)")}
    upd = op in (33, 35, 41, 43, 37, 39, 45, 49, 51, 53, 55)
    base_op = op - 1 if upd else op
    if base_op in LD:
        fn, cv = LD[base_op]
        if upd:
            return "{ u64 ea = %s; %s = %s%s(ea); %s = ea; }" % (ea, R(rd), cv, fn, R(ra))
        return "%s = %s%s(%s);" % (R(rd), cv, fn, ea)
    ST = {36: ("wr32", "(u32)"), 38: ("wr8", "(u8)"), 44: ("wr16", "(u16)")}
    if base_op in ST:
        fn, cast = ST[base_op]
        if upd:
            return "{ u64 ea = %s; %s(ea, %s%s); %s = ea; }" % (ea, fn, cast, R(rd), R(ra))
        return "%s(%s, %s%s);" % (fn, ea, cast, R(rd))
    if base_op in (48, 50):
        fn = "(double)rdf32" if base_op == 48 else "rdf64"
        if upd:
            return "{ u64 ea = %s; %s.f = %s(ea); %s = ea; }" % (ea, F(rd), fn, R(ra))
        return "%s.f = %s(%s);" % (F(rd), fn, ea)
    if base_op in (52, 54):
        fn = "wrf32" if base_op == 52 else "wrf64"
        cv = "(float)" if base_op == 52 else ""
        if upd:
            return "{ u64 ea = %s; %s(ea, %s%s.f); %s = ea; }" % (ea, fn, cv, F(rd), R(ra))
        return "%s(%s, %s%s.f);" % (fn, ea, cv, F(rd))
    if op == 46:
        return "{ u64 ea = %s; for (int k = %d; k < 32; k++, ea += 4) c->r[k] = rd32(ea); }" % (ea, rd)
    if op == 47:
        return "{ u64 ea = %s; for (int k = %d; k < 32; k++, ea += 4) wr32(ea, (u32)c->r[k]); }" % (ea, rd)
    if op in (58, 62):
        ds = sext(w & 0xFFFC, 16)
        ea = "%s + %d" % (R(ra), ds) if ra else "(u64)%d" % ds
        x = w & 3
        if op == 58:
            if x == 0:
                return "%s = rd64(%s);" % (R(rd), ea)
            if x == 1:
                return "{ u64 ea = %s; %s = rd64(ea); %s = ea; }" % (ea, R(rd), R(ra))
            if x == 2:
                return "%s = (u64)(s64)(s32)rd32(%s);" % (R(rd), ea)
        else:
            if x == 0:
                return "wr64(%s, %s);" % (ea, R(rd))
            if x == 1:
                return "{ u64 ea = %s; wr64(ea, %s); %s = ea; }" % (ea, R(rd), R(ra))
        raise Unimpl()
    if op == 17:
        return "c->cia = 0x%x; ppu_syscall(c);" % a
    if op in (2, 3):  # tdi / twi
        to = rd
        x = "(s64)%s" % R(ra) if op == 2 else "(s64)(s32)%s" % R(ra)
        ux = "(u64)%s" % R(ra) if op == 2 else "(u64)(u32)%s" % R(ra)
        uim = "(u64)%dll" % simm if op == 2 else "(u64)(u32)%d" % simm
        conds = []
        if to & 16: conds.append("%s < %d" % (x, simm))
        if to & 8: conds.append("%s > %d" % (x, simm))
        if to & 4: conds.append("%s == %d" % (x, simm))
        if to & 2: conds.append("%s < %s" % (ux, uim))
        if to & 1: conds.append("%s > %s" % (ux, uim))
        return "if (%s) ppu_trap(c, 0x%x);" % (" || ".join(conds) or "0", a)
    if op == 4:
        return emit_vmx(a, w)
    if op == 19:
        xo = (w >> 1) & 0x3FF
        if xo == 0:
            return "c->cr[%d] = c->cr[%d];" % (rd >> 2, ra >> 2)
        if xo == 150:
            return "__atomic_thread_fence(__ATOMIC_SEQ_CST);"
        crops = {33: "!(x | y)", 129: "x & !y", 193: "x ^ y", 225: "!(x & y)", 257: "x & y", 289: "x == y", 417: "x | !y", 449: "x | y"}
        if xo in crops:
            return "{ int x = CRBIT(c, %d), y = CRBIT(c, %d); CRSET(c, %d, %s); }" % (ra, rb, rd, crops[xo])
        raise Unimpl()
    if op == 31:
        return emit31(a, w, rd, ra, rb, rc)
    if op == 59:
        return emit_fp(a, w, True)
    if op == 63:
        return emit_fp(a, w, False)
    raise Unimpl()


def emit31(a, w, rd, ra, rb, rc):
    xo = (w >> 1) & 0x3FF
    ea = "%s + %s" % (R(ra), R(rb)) if ra else R(rb)
    rs = rd
    LOG = {28: "%s & %s", 60: "%s & ~%s", 124: "~(%s | %s)", 284: "~(%s ^ %s)", 316: "%s ^ %s",
           412: "%s | ~%s", 444: "%s | %s", 476: "~(%s & %s)"}

    def setra(e):
        if not rc:
            return "%s = %s;" % (R(ra), e)
        return "{ u64 r = %s; %s = r; %s }" % (e, R(ra), cr0())
    if xo in LOG:
        return setra(LOG[xo] % (R(rs), R(rb)))
    if xo == 0 or xo == 32:
        crf = rd >> 2
        L = rd & 1
        if xo == 0:
            x, y = ("(s64)%s" % R(ra), "(s64)%s" % R(rb)) if L else ("(s32)%s" % R(ra), "(s32)%s" % R(rb))
            return "c->cr[%d] = cmp_s(%s, %s, c->xer_so);" % (crf, x, y)
        x, y = (R(ra), R(rb)) if L else ("(u32)%s" % R(ra), "(u32)%s" % R(rb))
        return "c->cr[%d] = cmp_u(%s, %s, c->xer_so);" % (crf, x, y)
    if xo == 922: return setra("(u64)(s64)(s16)%s" % R(rs))
    if xo == 954: return setra("(u64)(s64)(s8)%s" % R(rs))
    if xo == 986: return setra("(u64)(s64)(s32)%s" % R(rs))
    if xo == 26: return setra("(u64)((u32)%s ? __builtin_clz((u32)%s) : 32)" % (R(rs), R(rs)))
    if xo == 58: return setra("(u64)(%s ? __builtin_clzll(%s) : 64)" % (R(rs), R(rs)))
    if xo == 24: return setra("(%s & 32) ? 0 : (u64)(u32)((u32)%s << (%s & 31))" % (R(rb), R(rs), R(rb)))
    if xo == 536: return setra("(%s & 32) ? 0 : (u64)((u32)%s >> (%s & 31))" % (R(rb), R(rs), R(rb)))
    if xo == 27: return setra("(%s & 64) ? 0 : %s << (%s & 63)" % (R(rb), R(rs), R(rb)))
    if xo == 539: return setra("(%s & 64) ? 0 : %s >> (%s & 63)" % (R(rb), R(rs), R(rb)))
    if xo == 792:
        s = ("{ s32 x = (s32)%s; unsigned n = %s & 63; s64 r; if (n > 31) { r = x >> 31; c->xer_ca = x < 0; } "
             "else { r = x >> n; c->xer_ca = x < 0 && ((u32)x & ((1u << n) - 1)); } %s = (u64)r;" % (R(rs), R(rb), R(ra)))
        return s + (" " + cr0("r") if rc else "") + " }"
    if xo == 824:
        n = rb
        s = "{ s32 x = (s32)%s; s64 r = x >> %d; c->xer_ca = x < 0 && ((u32)x & 0x%xu); %s = (u64)r;" % (R(rs), n, (1 << n) - 1, R(ra))
        return s + (" " + cr0("r") if rc else "") + " }"
    if xo == 794:
        s = ("{ s64 x = (s64)%s; unsigned n = %s & 127; s64 r; if (n > 63) { r = x >> 63; c->xer_ca = x < 0; } "
             "else { r = x >> n; c->xer_ca = x < 0 && n && ((u64)x << (64 - n)); } %s = (u64)r;" % (R(rs), R(rb), R(ra)))
        return s + (" " + cr0("r") if rc else "") + " }"
    if xo in (826, 827):
        n = rb | ((w & 2) << 4)
        m = (1 << n) - 1
        s = "{ s64 x = (s64)%s; s64 r = x >> %d; c->xer_ca = x < 0 && ((u64)x & 0x%xull); %s = (u64)r;" % (R(rs), n, m, R(ra))
        return s + (" " + cr0("r") if rc else "") + " }"
    # loads / stores indexed
    LDX = {23: ("rd32", "(u64)", 0), 55: ("rd32", "(u64)", 1), 87: ("rd8", "(u64)", 0), 119: ("rd8", "(u64)", 1),
           279: ("rd16", "(u64)", 0), 311: ("rd16", "(u64)", 1), 343: ("rd16", "(u64)(s64)(s16)", 0),
           375: ("rd16", "(u64)(s64)(s16)", 1), 21: ("rd64", "", 0), 53: ("rd64", "", 1),
           341: ("rd32", "(u64)(s64)(s32)", 0), 373: ("rd32", "(u64)(s64)(s32)", 1),
           534: ("rd32", "(u64)__builtin_bswap32", 0), 790: ("rd16", "(u64)__builtin_bswap16", 0),
           532: ("rd64", "__builtin_bswap64", 0)}
    if xo in LDX:
        fn, cv, up = LDX[xo]
        if up:
            return "{ u64 ea = %s; %s = %s(%s(ea)); %s = ea; }" % (ea, R(rd), cv, fn, R(ra))
        return "%s = %s(%s(%s));" % (R(rd), cv, fn, ea)
    STX = {151: ("wr32", "(u32)%s", 0), 183: ("wr32", "(u32)%s", 1), 215: ("wr8", "(u8)%s", 0), 247: ("wr8", "(u8)%s", 1),
           407: ("wr16", "(u16)%s", 0), 439: ("wr16", "(u16)%s", 1), 149: ("wr64", "%s", 0), 181: ("wr64", "%s", 1),
           662: ("wr32", "__builtin_bswap32((u32)%s)", 0), 918: ("wr16", "__builtin_bswap16((u16)%s)", 0),
           660: ("wr64", "__builtin_bswap64(%s)", 0)}
    if xo in STX:
        fn, cv, up = STX[xo]
        val = cv % R(rs)
        if up:
            return "{ u64 ea = %s; %s(ea, %s); %s = ea; }" % (ea, fn, val, R(ra))
        return "%s(%s, %s);" % (fn, ea, val)
    FLDX = {535: ("(double)rdf32", 0), 567: ("(double)rdf32", 1), 599: ("rdf64", 0), 631: ("rdf64", 1)}
    if xo in FLDX:
        fn, up = FLDX[xo]
        if up:
            return "{ u64 ea = %s; %s.f = %s(ea); %s = ea; }" % (ea, F(rd), fn, R(ra))
        return "%s.f = %s(%s);" % (F(rd), fn, ea)
    FSTX = {663: ("wrf32", "(float)", 0), 695: ("wrf32", "(float)", 1), 727: ("wrf64", "", 0), 759: ("wrf64", "", 1)}
    if xo in FSTX:
        fn, cv, up = FSTX[xo]
        if up:
            return "{ u64 ea = %s; %s(ea, %s%s.f); %s = ea; }" % (ea, fn, cv, F(rs), R(ra))
        return "%s(%s, %s%s.f);" % (fn, ea, cv, F(rs))
    if xo == 983:
        return "wr32(%s, (u32)%s.u);" % (ea, F(rs))
    # vector memory
    if xo in (103, 359, 7, 39, 71):
        return "%s = rdv(%s);" % (V(rd), ea)
    if xo in (231, 487):
        return "wrv(%s, %s);" % (ea, V(rs))
    if xo == 135:
        return "{ u64 ea = %s; wr8(ea, VB(%s, ea & 15)); }" % (ea, V(rs))
    if xo == 167:
        return "{ u64 ea = (%s) & ~1ull; wr16(ea, VH(%s, (ea & 15) >> 1)); }" % (ea, V(rs))
    if xo == 199:
        return "{ u64 ea = (%s) & ~3ull; wr32(ea, VW(%s, (ea & 15) >> 2)); }" % (ea, V(rs))
    if xo == 6:
        return "%s = vec_lvsl((u32)(%s));" % (V(rd), ea)
    if xo == 38:
        return "%s = vec_lvsr((u32)(%s));" % (V(rd), ea)
    if xo in (519, 775):
        return "%s = vec_lvlx((u32)(%s));" % (V(rd), ea)
    if xo in (551, 807):
        return "%s = vec_lvrx((u32)(%s));" % (V(rd), ea)
    if xo in (647, 903):
        return "vec_stvlx((u32)(%s), %s);" % (ea, V(rs))
    if xo in (679, 935):
        return "vec_stvrx((u32)(%s), %s);" % (ea, V(rs))
    # atomics
    if xo == 20:
        return "{ u64 ea = %s; c->reserve_addr = (u32)ea; c->reserve_ver = line_begin((u32)ea); c->reserve_val = rd32(ea); %s = c->reserve_val; }" % (ea, R(rd))
    if xo == 84:
        return "{ u64 ea = %s; c->reserve_addr = (u32)ea; c->reserve_ver = line_begin((u32)ea); c->reserve_val = rd64(ea); %s = c->reserve_val; }" % (ea, R(rd))
    if xo == 150:
        return "c->cr[0] = (ppu_stwcx(c, %s, (u32)%s) ? 2 : 0) | c->xer_so;" % (ea, R(rs))
    if xo == 214:
        return "c->cr[0] = (ppu_stdcx(c, %s, %s) ? 2 : 0) | c->xer_so;" % (ea, R(rs))
    # cache / sync
    if xo in (598, 854):
        return "__atomic_thread_fence(__ATOMIC_SEQ_CST);"
    if xo in (54, 86, 246, 278, 470, 982, 822, 342, 374):
        return ";"
    if xo == 1014:
        return "memset(G + ((u32)(%s) & ~127u), 0, 128);" % ea
    # CR / SPR
    if xo == 19:
        return "%s = cr_get(c);" % R(rd)
    if xo == 144:
        fxm = (w >> 12) & 0xFF
        return "cr_set(c, (u32)%s, 0x%x);" % (R(rs), fxm)
    if xo in (339, 371):
        spr = ((w >> 16) & 31) | (((w >> 11) & 31) << 5)
        if spr == 1:
            return "%s = ((u64)c->xer_so << 31) | ((u64)c->xer_ov << 30) | ((u64)c->xer_ca << 29) | c->xer_cnt;" % R(rd)
        if spr in SPR:
            return "%s = %s;" % (R(rd), SPR[spr])
        if spr == 268:
            return "%s = ppu_timebase();" % R(rd)
        if spr == 269:
            return "%s = ppu_timebase() >> 32;" % R(rd)
        raise Unimpl()
    if xo == 467:
        spr = ((w >> 16) & 31) | (((w >> 11) & 31) << 5)
        if spr == 1:
            return "{ u64 x = %s; c->xer_so = (x >> 31) & 1; c->xer_ov = (x >> 30) & 1; c->xer_ca = (x >> 29) & 1; c->xer_cnt = x & 0x7f; }" % R(rs)
        if spr in (8, 9):
            return "%s = %s;" % (SPR[spr], R(rs))
        if spr == 256:
            return "c->vrsave = (u32)%s;" % R(rs)
        raise Unimpl()
    if xo in (4, 68):
        to = rd
        if xo == 4:
            x, y, ux, uy = "(s32)%s" % R(ra), "(s32)%s" % R(rb), "(u32)%s" % R(ra), "(u32)%s" % R(rb)
        else:
            x, y, ux, uy = "(s64)%s" % R(ra), "(s64)%s" % R(rb), R(ra), R(rb)
        conds = []
        if to & 16: conds.append("%s < %s" % (x, y))
        if to & 8: conds.append("%s > %s" % (x, y))
        if to & 4: conds.append("%s == %s" % (x, y))
        if to & 2: conds.append("%s < %s" % (ux, uy))
        if to & 1: conds.append("%s > %s" % (ux, uy))
        return "if (%s) ppu_trap(c, 0x%x);" % (" || ".join(conds) or "0", a)
    # XO-form arithmetic
    xo9 = (w >> 1) & 0x1FF
    oe = (w >> 10) & 1
    A, B = R(ra), R(rb)
    ar = {
        266: ("%s + %s" % (A, B), None),
        40: ("%s - %s" % (B, A), None),
        104: ("(u64)-(s64)%s" % A, None),
        235: ("(u64)((s64)(s32)%s * (s32)%s)" % (A, B), None),
        233: ("(u64)((s64)%s * (s64)%s)" % (A, B), None),
        75: ("(u64)(s64)(s32)(((s64)(s32)%s * (s32)%s) >> 32)" % (A, B), None),
        11: ("(u64)(u32)(((u64)(u32)%s * (u32)%s) >> 32)" % (A, B), None),
        73: ("(u64)(((s128)(s64)%s * (s64)%s) >> 64)" % (A, B), None),
        9: ("(u64)(((u128)%s * %s) >> 64)" % (A, B), None),
        491: ("((s32)%s == 0 || ((s32)%s == INT32_MIN && (s32)%s == -1)) ? 0 : (u64)(u32)((s32)%s / (s32)%s)" % (B, A, B, A, B), None),
        459: ("(u32)%s == 0 ? 0 : (u64)((u32)%s / (u32)%s)" % (B, A, B), None),
        489: ("((s64)%s == 0 || ((s64)%s == INT64_MIN && (s64)%s == -1)) ? 0 : (u64)((s64)%s / (s64)%s)" % (B, A, B, A, B), None),
        457: ("%s == 0 ? 0 : %s / %s" % (B, A, B), None),
        10: (None, "(u128)%s + %s" % (A, B)),
        8: (None, "(u128)(u64)~%s + %s + 1" % (A, B)),
        138: (None, "(u128)%s + %s + c->xer_ca" % (A, B)),
        136: (None, "(u128)(u64)~%s + %s + c->xer_ca" % (A, B)),
        202: (None, "(u128)%s + c->xer_ca" % A),
        200: (None, "(u128)(u64)~%s + c->xer_ca" % A),
        234: (None, "(u128)%s + c->xer_ca + 0xFFFFFFFFFFFFFFFFull" % A),
        232: (None, "(u128)(u64)~%s + c->xer_ca + 0xFFFFFFFFFFFFFFFFull" % A),
    }
    if xo9 in ar:
        e, carry = ar[xo9]
        if carry:
            s = "{ u128 t = %s; u64 r = (u64)t; c->xer_ca = (u8)(t >> 64); %s = r;" % (carry, R(rd))
        else:
            s = "{ u64 r = %s; %s = r;" % (e, R(rd))
        if oe:
            s += " /* OE ignored */"
        if rc:
            s += " " + cr0()
        return s + " }"
    raise Unimpl()


def emit_fp(a, w, single):
    fd, fa, fb, fc = (w >> 21) & 31, (w >> 16) & 31, (w >> 11) & 31, (w >> 6) & 31
    rc = w & 1
    xo5 = (w >> 1) & 31
    xo10 = (w >> 1) & 0x3FF
    A, B, C = F(fa) + ".f", F(fb) + ".f", F(fc) + ".f"

    def res(e):
        if single:
            e = "(double)(float)(%s)" % e
        s = "%s.f = %s;" % (F(fd), e)
        if rc:
            s += " c->cr[1] = c->fpscr >> 28;"
        return s
    if xo5 == 18: return res("%s / %s" % (A, B))
    if xo5 == 20: return res("%s - %s" % (A, B))
    if xo5 == 21: return res("%s + %s" % (A, B))
    if xo5 == 22: return res("sqrt(%s)" % B)
    if xo5 == 25: return res("%s * %s" % (A, C))
    if xo5 == 29: return res("fma(%s, %s, %s)" % (A, C, B))
    if xo5 == 28: return res("fma(%s, %s, -%s)" % (A, C, B))
    if xo5 == 31: return res("-fma(%s, %s, %s)" % (A, C, B))
    if xo5 == 30: return res("-fma(%s, %s, -%s)" % (A, C, B))
    if xo5 == 24: return res("ppu_fres(%s)" % B)
    if xo5 == 26: return res("ppu_frsqrte(%s)" % B)
    if xo5 == 23 and not single: return res("%s >= 0.0 ? %s : %s" % (A, C, B))
    if single:
        raise Unimpl()
    if xo10 in (0, 32):
        return "c->cr[%d] = cmp_f(%s, %s);" % (fd >> 2, A, B)
    if xo10 == 12: return res("(double)(float)%s" % B)
    if xo10 == 72: return "%s.u = %s.u;" % (F(fd), F(fb))
    if xo10 == 40: return "%s.u = %s.u ^ 0x8000000000000000ull;" % (F(fd), F(fb))
    if xo10 == 264: return "%s.u = %s.u & 0x7FFFFFFFFFFFFFFFull;" % (F(fd), F(fb))
    if xo10 == 136: return "%s.u = %s.u | 0x8000000000000000ull;" % (F(fd), F(fb))
    if xo10 == 15: return "%s.u = (u64)(u32)cvt_d2s32_sat(trunc(%s));" % (F(fd), B)
    if xo10 == 14: return "%s.u = (u64)(u32)cvt_d2s32_sat(nearbyint(%s));" % (F(fd), B)
    if xo10 == 815: return "%s.u = (u64)cvt_d2s64_sat(trunc(%s));" % (F(fd), B)
    if xo10 == 814: return "%s.u = (u64)cvt_d2s64_sat(nearbyint(%s));" % (F(fd), B)
    if xo10 == 846: return "%s.f = (double)%s.s;" % (F(fd), F(fb))
    if xo10 == 583: return "%s.u = c->fpscr;" % F(fd)
    if xo10 == 711:
        flm = (w >> 17) & 0xFF
        m = 0
        for i in range(8):
            if flm & (0x80 >> i):
                m |= 0xF << (28 - 4 * i)
        return "c->fpscr = (c->fpscr & ~0x%xu) | ((u32)%s.u & 0x%xu);" % (m, F(fb), m)
    if xo10 == 70: return "c->fpscr &= ~(0x80000000u >> %d);" % fd
    if xo10 == 38: return "c->fpscr |= (0x80000000u >> %d);" % fd
    if xo10 == 134:
        imm = (w >> 12) & 15
        sh = 28 - 4 * (fd >> 2)
        return "c->fpscr = (c->fpscr & ~(0xFu << %d)) | (%du << %d);" % (sh, imm, sh)
    if xo10 == 64:
        sh = 28 - 4 * (fa >> 2)
        return "c->cr[%d] = (c->fpscr >> %d) & 15;" % (fd >> 2, sh)
    raise Unimpl()


# ---------------------------------------------------------------- function emission

def gen_function(img, word, start, starts, toc, stats):
    addrs, labels, tables, unresolved = build_function(img, word, start, starts, toc)
    stats["unresolved_bctr"] += len(unresolved)
    out = ["void f_%08x(PPUContext *restrict c) {" % start]
    aset = set(addrs)
    if addrs and addrs[0] != start:
        # code below the entry (reached by backward jumps) is emitted first in address order
        out.append("  goto L_%08x;" % start)
        labels = labels | {start}
    for a in addrs:
        if a in labels:
            out.append("L_%08x:" % a)
        w = word(a)
        k, t = flow(a, w)
        if k == "normal":
            if w == 0 or (w >> 26) == 0:
                line = "ppu_unimpl(c, 0x%x, 0x%08x); return;" % (a, w)
                stats["unimpl"] += 1
            else:
                try:
                    line = emit(img, a, w)
                except Unimpl:
                    line = "ppu_unimpl(c, 0x%x, 0x%08x);" % (a, w)
                    stats["unimpl"] += 1
                    stats["unimpl_words"][w >> 26, (w >> 1) & 0x3FF] += 1
        elif k == "getpc":
            line = "c->lr = 0x%x;" % (a + 4)
        elif k in ("jump", "cjump"):
            bo, bi = (w >> 21) & 31, (w >> 16) & 31
            if not img.is_code(t):
                tgt = "{ ppu_bad_jump(c, 0x%x, 0x%x); return; }" % (a, t)
            elif t in starts and t != start:
                tgt = "{ f_%08x(c); return; }" % t
            else:
                tgt = "goto L_%08x;" % t
            if k == "jump":
                line = tgt
            else:
                pre, cond = cond_expr(bo, bi)
                line = "%sif (%s) %s" % (pre, cond, tgt)
        elif k in ("call", "ccall"):
            if img.is_code(t) and t in starts:
                call = "{ c->lr = 0x%x; f_%08x(c); }" % (a + 4, t)
            else:
                call = "{ c->lr = 0x%x; c->cia = 0x%x; ppu_call(c, 0x%x); }" % (a + 4, a, t)
            if k == "call":
                line = call
            else:
                pre, cond = cond_expr((w >> 21) & 31, (w >> 16) & 31)
                line = "%sif (%s) %s" % (pre, cond, call)
        elif k in ("ret", "cret"):
            if k == "ret":
                line = "return;"
            else:
                pre, cond = cond_expr((w >> 21) & 31, (w >> 16) & 31)
                line = "%sif (%s) return;" % (pre, cond)
        elif k == "callind_lr":
            pre, cond = cond_expr((w >> 21) & 31, (w >> 16) & 31)
            line = "%sif (%s) { u32 t = (u32)c->lr; c->lr = 0x%x; c->cia = 0x%x; ppu_call(c, t); }" % (pre, cond, a + 4, a)
        elif k == "callind":
            pre, cond = cond_expr(((w >> 21) & 31) | 4, (w >> 16) & 31)  # bcctr never decrements ctr
            line = "if (%s) { c->lr = 0x%x; c->cia = 0x%x; ppu_call(c, (u32)c->ctr); }" % (cond, a + 4, a)
        else:  # jumpind / cjumpind
            if a in tables:
                cases = " ".join("case 0x%x: goto L_%08x;" % (x, x) if (x == start or x not in starts)
                                 else "case 0x%x: f_%08x(c); return;" % (x, x) for x in sorted(set(tables[a])))
                body = "switch ((u32)c->ctr) { %s default: ppu_bad_jump(c, 0x%x, c->ctr); return; }" % (cases, a)
            else:
                body = "{ c->cia = 0x%x; ppu_call(c, (u32)c->ctr); return; }" % a
            if k == "jumpind":
                line = body
            else:
                pre, cond = cond_expr(((w >> 21) & 31) | 4, (w >> 16) & 31)
                line = "if (%s) %s" % (cond, body if body.startswith("{") else "{ %s }" % body)
        out.append("  " + line)
        # fallthrough into another function's start = tail call
        nxt = a + 4
        if k not in ("jump", "ret", "jumpind") and nxt not in aset and nxt in starts:
            out.append("  f_%08x(c); return;" % nxt)
    out.append("}")
    stats["insns"] += len(addrs)
    stats["tables"] += len(tables)
    return "\n".join(out)


def main():
    elf, outdir = sys.argv[1], sys.argv[2]
    extra = []
    only = mod = None
    args = sys.argv[3:]
    while args:
        k = args.pop(0)
        if k == "--extra-starts":
            for line in open(args.pop(0)):
                line = line.split("#")[0].strip()
                if line:
                    extra.append(int(line, 16))
        elif k == "--module":    # a second module (decrypted system library, see tools/prxinfo.py --elf)
            mod = args.pop(0)
        elif k == "--only":
            only = [int(x, 16) for x in args.pop(0).split(",")]
    img = Image(elf)
    starts, opd, main_toc, word = discover(img, extra)
    print("text 0x%x-0x%x, %d starts (%d from OPD), TOCs %s" % (
        img.text[0], img.text[1], len(starts), len(opd), " ".join(hex(t) for t in img.tocs)))
    os.makedirs(outdir, exist_ok=True)
    stats = defaultdict(int)
    stats["unimpl_words"] = defaultdict(int)
    todo = sorted(starts) if only is None else only
    per_file = 1500
    files = []
    pre = "ppu" if mod is None else "ppu_" + mod
    hdr = '#include "ppu.h"\n#include "ppu_inline.h"\n#include "%s_funcs.h"\n' % pre
    for fi in range(0, len(todo), per_file):
        chunk = todo[fi:fi + per_file]
        name = "%s_%03d.c" % (pre, fi // per_file)
        with open(os.path.join(outdir, name), "w", newline="\n") as f:
            f.write(hdr)
            for s in chunk:
                f.write(gen_function(img, word, s, starts, opd.get(s, main_toc), stats))
                f.write("\n\n")
        files.append(name)
    with open(os.path.join(outdir, pre + "_funcs.h"), "w", newline="\n") as f:
        f.write("#pragma once\n")
        for s in sorted(starts):
            f.write("void f_%08x(PPUContext *restrict c);\n" % s)
    with open(os.path.join(outdir, pre + "_table.c"), "w", newline="\n") as f:
        f.write('#include "ppu.h"\n#include "%s_funcs.h"\n' % pre)
        f.write("const u32 %s_func_addr[] = {\n" % pre)
        for s in todo:
            f.write("0x%x,\n" % s)
        f.write("};\nconst ppu_fn %s_func_ptr[] = {\n" % pre)
        for s in todo:
            f.write("f_%08x,\n" % s)
        f.write("};\nconst u32 %s_func_count = %d;\n" % (pre, len(todo)))
        if mod is None:
            f.write("const u32 ppu_entry_opd = 0x%x;\n" % img.entry)
    uw = stats.pop("unimpl_words")
    print("%d files; %s" % (len(files), {k: v for k, v in stats.items()}))
    for (op, xo), n in sorted(uw.items(), key=lambda x: -x[1])[:40]:
        print("  unimpl op %d xo %d: %d" % (op, xo, n))
    with open(os.path.join(outdir, "files.txt" if mod is None else mod + "_files.txt"), "w") as f:
        f.write("\n".join(files) + "\n")


if __name__ == "__main__":
    main()
