#!/usr/bin/env python3
"""Reference PPC64 (Cell PPU subset) interpreter for differential testing.

Written independently of recomp/ppu_gen.py (own decoding, Python ints, IEEE via struct)
so bugs in the recompiler's codegen show up as mismatches. Covers integer, branch,
load/store, scalar FP and the VMX subset the game uses. 64-bit mode (MSR.SF=1).
"""
import math
import struct

M64 = (1 << 64) - 1
M32 = (1 << 32) - 1


class Fault(Exception):
    pass


def s64(x):
    x &= M64
    return x - (1 << 64) if x >> 63 else x


def s32(x):
    x &= M32
    return x - (1 << 32) if x >> 31 else x


def sx(x, bits):
    x &= (1 << bits) - 1
    return x - (1 << bits) if x >> (bits - 1) else x


def bits(w, a, b):
    """IBM bit numbering: bits a..b inclusive of a 32-bit word."""
    return (w >> (31 - b)) & ((1 << (b - a + 1)) - 1)


def rol64(x, n):
    n &= 63
    x &= M64
    return ((x << n) | (x >> (64 - n))) & M64 if n else x


def mask(mb, me):
    m = 0
    i = mb
    while True:
        m |= 1 << (63 - i)
        if i == me:
            break
        i = (i + 1) & 63
    return m


def f2u(d):
    return struct.unpack("<Q", struct.pack("<d", d))[0]


def u2f(u):
    return struct.unpack("<d", struct.pack("<Q", u & M64))[0]


def single(d):
    try:
        return struct.unpack("<f", struct.pack("<f", d))[0]
    except OverflowError:
        return math.copysign(math.inf, d)


def f32u(f):
    try:
        return struct.unpack(">I", struct.pack(">f", f))[0]
    except OverflowError:
        return 0x7F800000 if f > 0 else 0xFF800000


def u2f32(u):
    return struct.unpack(">f", struct.pack(">I", u & M32))[0]


class Mem:
    def __init__(self):
        self.regions = []  # (base, bytearray)

    def add(self, base, data):
        self.regions.append((base, bytearray(data)))

    def find(self, a, n):
        for base, buf in self.regions:
            if base <= a and a + n <= base + len(buf):
                return buf, a - base
        raise Fault("unmapped 0x%x" % a)

    def rd(self, a, n):
        buf, o = self.find(a & M32, n)
        return bytes(buf[o:o + n])

    def wr(self, a, data):
        buf, o = self.find(a & M32, len(data))
        buf[o:o + len(data)] = data

    def r(self, a, n):
        return int.from_bytes(self.rd(a, n), "big")

    def w(self, a, n, v):
        self.wr(a, (v & ((1 << (8 * n)) - 1)).to_bytes(n, "big"))


class CPU:
    def __init__(self, mem):
        self.mem = mem
        self.gpr = [0] * 32
        self.fpr = [0] * 32       # raw 64-bit patterns
        self.vr = [bytes(16)] * 32  # 16 bytes, BE order
        self.cr = 0
        self.ca = 0
        self.so = 0
        self.lr = 0
        self.ctr = 0
        self.pc = 0

    # ---- CR helpers
    def crfield(self, n):
        return (self.cr >> (28 - 4 * n)) & 15

    def setcrf(self, n, v):
        sh = 28 - 4 * n
        self.cr = (self.cr & ~(15 << sh) & M32) | ((v & 15) << sh)

    def crbit(self, b):
        return (self.cr >> (31 - b)) & 1

    def setcrbit(self, b, v):
        if v:
            self.cr |= 1 << (31 - b)
        else:
            self.cr &= ~(1 << (31 - b)) & M32

    def cmp(self, n, a, b):
        self.setcrf(n, (8 if a < b else 4 if a > b else 2) | self.so)

    def rec(self, v):
        self.cmp(0, s64(v), 0)

    def f(self, i):
        return u2f(self.fpr[i])

    def setf(self, i, d):
        self.fpr[i] = f2u(d)

    # ---- vector lanes (BE element order)
    def vw(self, i):
        return list(struct.unpack(">4I", self.vr[i]))

    def vf(self, i):
        return [u2f32(x) for x in self.vw(i)]

    def vh(self, i):
        return list(struct.unpack(">8H", self.vr[i]))

    def vb(self, i):
        return list(self.vr[i])

    def setvw(self, i, l):
        self.vr[i] = struct.pack(">4I", *[x & M32 for x in l])

    def setvf(self, i, l):
        self.setvw(i, [f32u(x) for x in l])

    def setvh(self, i, l):
        self.vr[i] = struct.pack(">8H", *[x & 0xFFFF for x in l])

    def setvb(self, i, l):
        self.vr[i] = bytes(x & 0xFF for x in l)

    def run(self, pc, stop, limit=2000000):
        self.pc = pc
        n = 0
        while self.pc != stop:
            n += 1
            if n > limit:
                raise Fault("timeout")
            w = self.mem.r(self.pc, 4)
            self.step(w)

    # ---- one instruction
    def step(self, w):
        op = w >> 26
        pc = self.pc
        nxt = pc + 4
        D, A, B, C = bits(w, 6, 10), bits(w, 11, 15), bits(w, 16, 20), bits(w, 21, 25)
        Rc = w & 1
        si = sx(w & 0xFFFF, 16)
        ui = w & 0xFFFF
        g = self.gpr
        ra0 = g[A] if A else 0

        if op == 18:
            li = sx(w & 0x3FFFFFC, 26)
            tgt = (li if w & 2 else pc + li) & M32
            if w & 1:
                self.lr = nxt
            self.pc = tgt
            return
        if op in (16, 19) and (op == 16 or bits(w, 21, 30) in (16, 528)):
            BO, BI = D, A
            if op == 19 and bits(w, 21, 30) == 528:
                ctr_ok = True
            else:
                if not BO & 4:
                    self.ctr = (self.ctr - 1) & M64
                ctr_ok = bool(BO & 4) or ((self.ctr != 0) ^ bool(BO & 2))
            cond_ok = bool(BO & 16) or (self.crbit(BI) == ((BO >> 3) & 1))
            if op == 16:
                tgt = (sx(w & 0xFFFC, 16) + (0 if w & 2 else pc)) & M32
            elif bits(w, 21, 30) == 16:
                tgt = self.lr & ~3 & M32
            else:
                tgt = self.ctr & ~3 & M32
            if w & 1:
                self.lr = nxt
            self.pc = tgt if (ctr_ok and cond_ok) else nxt
            return
        self.pc = nxt
        if op == 14:
            g[D] = (ra0 + si) & M64
        elif op == 15:
            g[D] = (ra0 + (si << 16)) & M64
        elif op == 7:
            g[D] = (s64(g[A]) * si) & M64
        elif op == 8:
            t = (~g[A] & M64) + (si & M64) + 1
            g[D] = t & M64
            self.ca = t >> 64
        elif op in (12, 13):
            t = g[A] + (si & M64)
            g[D] = t & M64
            self.ca = t >> 64
            if op == 13:
                self.rec(g[D])
        elif op == 10:
            L = bits(w, 10, 10)
            a = g[A] if L else g[A] & M32
            self.cmp(bits(w, 6, 8), a, ui)
        elif op == 11:
            L = bits(w, 10, 10)
            a = s64(g[A]) if L else s32(g[A])
            self.cmp(bits(w, 6, 8), a, si)
        elif op == 24:
            g[A] = g[D] | ui
        elif op == 25:
            g[A] = g[D] | (ui << 16)
        elif op == 26:
            g[A] = g[D] ^ ui
        elif op == 27:
            g[A] = g[D] ^ (ui << 16)
        elif op == 28:
            g[A] = g[D] & ui
            self.rec(g[A])
        elif op == 29:
            g[A] = g[D] & (ui << 16)
            self.rec(g[A])
        elif op in (20, 21, 23):
            n = (g[B] & 31) if op == 23 else B
            lo = g[D] & M32
            r = rol64(lo | (lo << 32), n)
            m = mask(bits(w, 21, 25) + 32, bits(w, 26, 30) + 32)
            g[A] = (r & m) | (g[A] & ~m & M64) if op == 20 else r & m
            if Rc:
                self.rec(g[A])
        elif op == 30:
            sh = bits(w, 16, 20) | (bits(w, 30, 30) << 5)
            mbe = bits(w, 21, 26)
            mb = ((mbe & 1) << 5) | (mbe >> 1)
            k = bits(w, 27, 29)
            if k == 0:
                g[A] = rol64(g[D], sh) & mask(mb, 63)
            elif k == 1:
                g[A] = rol64(g[D], sh) & mask(0, mb)
            elif k == 2:
                g[A] = rol64(g[D], sh) & mask(mb, 63 - sh)
            elif k == 3:
                m = mask(mb, 63 - sh)
                g[A] = (rol64(g[D], sh) & m) | (g[A] & ~m & M64)
            else:
                k4 = bits(w, 27, 30)
                n = g[B] & 63
                if k4 == 8:
                    g[A] = rol64(g[D], n) & mask(mb, 63)
                elif k4 == 9:
                    g[A] = rol64(g[D], n) & mask(0, mb)
                else:
                    raise Fault("rld %x" % w)
            if Rc:
                self.rec(g[A])
        elif 32 <= op <= 55:
            self.dform(op, D, A, si, ra0)
        elif op == 58:
            ea = (ra0 + sx(w & 0xFFFC, 16)) & M64
            k = w & 3
            if k == 0:
                g[D] = self.mem.r(ea, 8)
            elif k == 1:
                g[D] = self.mem.r(ea, 8)
                g[A] = ea
            elif k == 2:
                g[D] = sx(self.mem.r(ea, 4), 32) & M64
        elif op == 62:
            ea = (ra0 + sx(w & 0xFFFC, 16)) & M64
            self.mem.w(ea, 8, g[D])
            if w & 3 == 1:
                g[A] = ea
        elif op == 19:
            x = bits(w, 21, 30)
            if x == 0:
                self.setcrf(D >> 2, self.crfield(A >> 2))
            elif x == 150:
                pass
            else:
                a, b = self.crbit(A), self.crbit(B)
                ops = {257: a & b, 449: a | b, 193: a ^ b, 225: 1 - (a & b), 33: 1 - (a | b),
                       289: 1 - (a ^ b), 129: a & (1 - b), 417: a | (1 - b)}
                if x not in ops:
                    raise Fault("op19 %d" % x)
                self.setcrbit(D, ops[x])
        elif op == 31:
            self.op31(w, D, A, B, Rc, ra0)
        elif op in (59, 63):
            self.fp(w, op == 59)
        elif op == 4:
            self.vmx(w)
        else:
            raise Fault("op %d" % op)
        for i in range(32):
            g[i] &= M64

    def dform(self, op, D, A, si, ra0):
        g = self.gpr
        ea = (ra0 + si) & M64
        upd = op in (33, 35, 37, 39, 41, 43, 45, 49, 51, 53, 55)
        base = op & ~1 if upd else op
        m = self.mem
        if base == 32:
            g[D] = m.r(ea, 4)
        elif base == 34:
            g[D] = m.r(ea, 1)
        elif base == 40:
            g[D] = m.r(ea, 2)
        elif base == 42:
            g[D] = sx(m.r(ea, 2), 16) & M64
        elif base == 36:
            m.w(ea, 4, g[D])
        elif base == 38:
            m.w(ea, 1, g[D])
        elif base == 44:
            m.w(ea, 2, g[D])
        elif base == 46 and op == 46:
            for k in range(D, 32):
                g[k] = m.r(ea + 4 * (k - D), 4)
        elif base == 46 and op == 47:
            for k in range(D, 32):
                m.w(ea + 4 * (k - D), 4, g[k])
        elif base == 48:
            self.fpr[D] = f2u(u2f32(m.r(ea, 4)))
        elif base == 50:
            self.fpr[D] = m.r(ea, 8)
        elif base == 52:
            m.w(ea, 4, f32u(single(self.f(D))))
        elif base == 54:
            m.w(ea, 8, self.fpr[D])
        else:
            raise Fault("dform %d" % op)
        if upd:
            g[A] = ea

    def op31(self, w, D, A, B, Rc, ra0):
        g = self.gpr
        m = self.mem
        x = bits(w, 21, 30)
        ea = (ra0 + g[B]) & M64
        S = D

        def setA(v):
            g[A] = v & M64
            if Rc:
                self.rec(g[A])
        if x == 0:
            L = D & 1
            self.cmp(D >> 2, s64(g[A]) if L else s32(g[A]), s64(g[B]) if L else s32(g[B]))
        elif x == 32:
            L = D & 1
            self.cmp(D >> 2, g[A] if L else g[A] & M32, g[B] if L else g[B] & M32)
        elif x == 28: setA(g[S] & g[B])
        elif x == 60: setA(g[S] & ~g[B])
        elif x == 444: setA(g[S] | g[B])
        elif x == 412: setA(g[S] | ~g[B])
        elif x == 316: setA(g[S] ^ g[B])
        elif x == 124: setA(~(g[S] | g[B]))
        elif x == 476: setA(~(g[S] & g[B]))
        elif x == 284: setA(~(g[S] ^ g[B]))
        elif x == 954: setA(sx(g[S], 8))
        elif x == 922: setA(sx(g[S], 16))
        elif x == 986: setA(sx(g[S], 32))
        elif x == 26:
            v = g[S] & M32
            setA(32 - v.bit_length())
        elif x == 58:
            setA(64 - (g[S] & M64).bit_length())
        elif x == 24:
            n = g[B] & 63
            setA(0 if n > 31 else ((g[S] & M32) << n) & M32)
        elif x == 536:
            n = g[B] & 63
            setA(0 if n > 31 else (g[S] & M32) >> n)
        elif x == 27:
            n = g[B] & 127
            setA(0 if n > 63 else g[S] << n)
        elif x == 539:
            n = g[B] & 127
            setA(0 if n > 63 else g[S] >> n)
        elif x in (792, 824):
            n = (g[B] & 63) if x == 792 else B
            v = s32(g[S])
            if n > 31:
                r = -1 if v < 0 else 0
                self.ca = 1 if v < 0 else 0
            else:
                r = v >> n
                self.ca = 1 if v < 0 and (v & ((1 << n) - 1)) else 0
            setA(r)
        elif x in (794, 826, 827):
            n = (g[B] & 127) if x == 794 else (B | (bits(w, 30, 30) << 5))
            v = s64(g[S])
            if n > 63:
                r = -1 if v < 0 else 0
                self.ca = 1 if v < 0 else 0
            else:
                r = v >> n
                self.ca = 1 if v < 0 and (v & ((1 << n) - 1)) else 0
            setA(r)
        elif x in (23, 55): g[D] = m.r(ea, 4)
        elif x in (87, 119): g[D] = m.r(ea, 1)
        elif x in (279, 311): g[D] = m.r(ea, 2)
        elif x in (343, 375): g[D] = sx(m.r(ea, 2), 16) & M64
        elif x in (21, 53): g[D] = m.r(ea, 8)
        elif x in (341, 373): g[D] = sx(m.r(ea, 4), 32) & M64
        elif x == 534: g[D] = int.from_bytes(m.rd(ea, 4), "little")
        elif x == 790: g[D] = int.from_bytes(m.rd(ea, 2), "little")
        elif x in (151, 183): m.w(ea, 4, g[S])
        elif x in (215, 247): m.w(ea, 1, g[S])
        elif x in (407, 439): m.w(ea, 2, g[S])
        elif x in (149, 181): m.w(ea, 8, g[S])
        elif x == 662: m.wr(ea, (g[S] & M32).to_bytes(4, "little"))
        elif x == 918: m.wr(ea, (g[S] & 0xFFFF).to_bytes(2, "little"))
        elif x in (535, 567): self.fpr[D] = f2u(u2f32(m.r(ea, 4)))
        elif x in (599, 631): self.fpr[D] = m.r(ea, 8)
        elif x in (663, 695): m.w(ea, 4, f32u(single(self.f(S))))
        elif x in (727, 759): m.w(ea, 8, self.fpr[S])
        elif x == 983: m.w(ea, 4, self.fpr[S] & M32)
        elif x in (103, 359, 7, 39, 71): self.vr[D] = m.rd(ea & ~15, 16)
        elif x in (231, 487): m.wr(ea & ~15, self.vr[S])
        elif x == 135: m.wr(ea, self.vr[S][ea & 15:(ea & 15) + 1])
        elif x == 167:
            e = ea & ~1
            m.wr(e, self.vr[S][e & 15:(e & 15) + 2])
        elif x == 199:
            e = ea & ~3
            m.wr(e, self.vr[S][e & 15:(e & 15) + 4])
        elif x == 6: self.setvb(D, [(ea & 15) + k for k in range(16)])
        elif x == 38: self.setvb(D, [16 - (ea & 15) + k for k in range(16)])
        elif x == 19: g[D] = self.cr
        elif x == 144:
            fxm = bits(w, 12, 19)
            for i in range(8):
                if fxm & (0x80 >> i):
                    self.setcrf(i, (g[S] >> (28 - 4 * i)) & 15)
        elif x in (339, 467):
            spr = bits(w, 11, 15) | (bits(w, 16, 20) << 5)
            if x == 339:
                g[D] = {8: self.lr, 9: self.ctr, 1: (self.so << 31) | (self.ca << 29)}[spr]
            else:
                if spr == 8: self.lr = g[S]
                elif spr == 9: self.ctr = g[S]
                elif spr == 1:
                    self.so, self.ca = (g[S] >> 31) & 1, (g[S] >> 29) & 1
                elif spr == 256: pass
                else: raise Fault("mtspr %d" % spr)
        elif x in (598, 854, 54, 86, 246, 278, 470, 982):
            pass
        elif x == 1014:
            m.wr(ea & ~127, bytes(128))
        else:
            xo = bits(w, 22, 30)
            a, b = g[A], g[B]
            if xo == 266: r = a + b
            elif xo == 40: r = b - a
            elif xo == 104: r = -s64(a)
            elif xo == 235: r = s32(a) * s32(b)
            elif xo == 233: r = s64(a) * s64(b)
            elif xo == 75: r = sx((s32(a) * s32(b)) >> 32, 32)
            elif xo == 11: r = ((a & M32) * (b & M32)) >> 32
            elif xo == 73: r = (s64(a) * s64(b)) >> 64
            elif xo == 9: r = (a * b) >> 64
            elif xo == 491:
                if s32(b) == 0 or (s32(a) == -(1 << 31) and s32(b) == -1): r = 0
                else: r = int(s32(a) / s32(b)) & M32
            elif xo == 459: r = 0 if b & M32 == 0 else (a & M32) // (b & M32)
            elif xo == 489:
                if s64(b) == 0 or (s64(a) == -(1 << 63) and s64(b) == -1): r = 0
                else:
                    q = abs(s64(a)) // abs(s64(b))
                    r = q if (s64(a) < 0) == (s64(b) < 0) else -q
            elif xo == 457: r = 0 if b == 0 else a // b
            elif xo in (10, 8, 138, 136, 202, 200, 234, 232):
                na = ~a & M64
                t = {10: a + b, 8: na + b + 1, 138: a + b + self.ca, 136: na + b + self.ca,
                     202: a + self.ca, 200: na + self.ca, 234: a + self.ca + M64, 232: na + self.ca + M64}[xo]
                self.ca = (t >> 64) & 1
                r = t
            else:
                raise Fault("op31 %d" % x)
            g[D] = r & M64
            if Rc:
                self.rec(g[D])

    def fp(self, w, sgl):
        D, A, B, C = bits(w, 6, 10), bits(w, 11, 15), bits(w, 16, 20), bits(w, 21, 25)
        x5 = bits(w, 26, 30)
        x10 = bits(w, 21, 30)
        a, b, c = self.f(A), self.f(B), self.f(C)

        def put(v):
            self.setf(D, single(v) if sgl else v)

        def fma(p, q, r):
            # exact via fractions-free trick: Python has math.fma from 3.13
            return math.fma(p, q, r)
        try:
            if x5 == 21: return put(a + b)
            if x5 == 20: return put(a - b)
            if x5 == 25: return put(a * c)
            if x5 == 18: return put(a / b if b != 0 else (math.copysign(math.inf, a) * math.copysign(1, b) if a == a and a != 0 else math.nan))
            if x5 == 22: return put(math.sqrt(b) if b >= 0 else math.nan)
            if x5 == 29: return put(fma(a, c, b))
            if x5 == 28: return put(fma(a, c, -b))
            if x5 == 31: return put(-fma(a, c, b))
            if x5 == 30: return put(-fma(a, c, -b))
            if x5 == 23 and not sgl: return put(c if a >= 0 else b)
        except (OverflowError, ValueError):
            return put(math.nan)
        if sgl:
            raise Fault("fp59 %d" % x5)
        if x10 in (0, 32):
            v = 1 if (a != a or b != b) else 8 if a < b else 4 if a > b else 2
            return self.setcrf(D >> 2, v)
        if x10 == 12: return put(single(b))
        if x10 == 72: self.fpr[D] = self.fpr[B]; return
        if x10 == 40: self.fpr[D] = self.fpr[B] ^ (1 << 63); return
        if x10 == 264: self.fpr[D] = self.fpr[B] & ~(1 << 63) & M64; return
        if x10 == 136: self.fpr[D] = self.fpr[B] | (1 << 63); return
        if x10 in (15, 14, 815, 814):
            lim = 31 if x10 in (15, 14) else 63
            if b != b:
                v = -(1 << lim)
            elif x10 in (15, 815):
                v = math.trunc(b) if abs(b) != math.inf else (1 << 70 if b > 0 else -(1 << 70))
            else:
                v = round(b) if abs(b) != math.inf else (1 << 70 if b > 0 else -(1 << 70))
            v = max(-(1 << lim), min((1 << lim) - 1, v))
            self.fpr[D] = (v & M32) if lim == 31 else (v & M64)
            return
        if x10 == 846: return put(float(s64(self.fpr[B])))
        raise Fault("fp63 %d" % x10)

    def vmx(self, w):
        D, A, B, C = bits(w, 6, 10), bits(w, 11, 15), bits(w, 16, 20), bits(w, 21, 25)
        x6 = w & 63
        x11 = w & 0x7FF
        if x6 == 46:
            return self.setvf(D, [math.fma(p, q, r) for p, q, r in zip(self.vf(A), self.vf(C), self.vf(B))])
        if x6 == 47:
            return self.setvf(D, [-math.fma(p, q, -r) for p, q, r in zip(self.vf(A), self.vf(C), self.vf(B))])
        if x6 == 42:
            a, b, c = (int.from_bytes(self.vr[k], "big") for k in (A, B, C))
            self.vr[D] = ((a & ~c) | (b & c)).to_bytes(16, "big")
            return
        if x6 == 43:
            ab = self.vr[A] + self.vr[B]
            self.vr[D] = bytes(ab[x & 31] for x in self.vr[C])
            return
        if x6 == 44:
            sh = bits(w, 22, 25)
            self.vr[D] = (self.vr[A] + self.vr[B])[sh:sh + 16]
            return
        if x11 == 10: return self.setvf(D, [p + q for p, q in zip(self.vf(A), self.vf(B))])
        if x11 == 74: return self.setvf(D, [p - q for p, q in zip(self.vf(A), self.vf(B))])
        if x11 == 128: return self.setvw(D, [p + q for p, q in zip(self.vw(A), self.vw(B))])
        if x11 == 1152: return self.setvw(D, [p - q for p, q in zip(self.vw(A), self.vw(B))])
        if x11 in (1028, 1092, 1156, 1284, 1220):
            a, b = int.from_bytes(self.vr[A], "big"), int.from_bytes(self.vr[B], "big")
            r = {1028: a & b, 1092: a & ~b, 1156: a | b, 1284: ~(a | b), 1220: a ^ b}[x11]
            self.vr[D] = (r & ((1 << 128) - 1)).to_bytes(16, "big")
            return
        if x11 == 652: return self.setvw(D, [self.vw(B)[A & 3]] * 4)
        if x11 == 908: return self.setvw(D, [sx(A, 5)] * 4)
        if x11 == 844: return self.setvh(D, [sx(A, 5)] * 8)
        if x11 == 780: return self.setvb(D, [sx(A, 5)] * 16)
        if x11 == 140:
            a, b = self.vw(A), self.vw(B)
            return self.setvw(D, [a[0], b[0], a[1], b[1]])
        if x11 == 396:
            a, b = self.vw(A), self.vw(B)
            return self.setvw(D, [a[2], b[2], a[3], b[3]])
        if x11 == 388: return self.setvw(D, [p << (q & 31) for p, q in zip(self.vw(A), self.vw(B))])
        if x11 == 644: return self.setvw(D, [p >> (q & 31) for p, q in zip(self.vw(A), self.vw(B))])
        if x11 == 900: return self.setvw(D, [s32(p) >> (q & 31) for p, q in zip(self.vw(A), self.vw(B))])
        if x11 == 842: return self.setvf(D, [single(s32(p) / (1 << A)) for p in self.vw(B)])
        if x11 == 778: return self.setvf(D, [single(p / (1 << A)) for p in self.vw(B)])
        if x11 == 970:
            out = []
            for p in self.vf(B):
                if p != p:
                    out.append(0)
                    continue
                v = p * (1 << A)
                v = max(-(1 << 31), min((1 << 31) - 1, math.trunc(v) if abs(v) != math.inf else (1 << 40 if v > 0 else -(1 << 40))))
                out.append(v)
            return self.setvw(D, out)
        if x11 == 1034: return self.setvf(D, [max(p, q) for p, q in zip(self.vf(A), self.vf(B))])
        if x11 == 1098: return self.setvf(D, [min(p, q) for p, q in zip(self.vf(A), self.vf(B))])
        if (w & 0x3FF) in (198, 454, 710, 134):
            x10 = w & 0x3FF
            if x10 == 134:
                r = [M32 if p == q else 0 for p, q in zip(self.vw(A), self.vw(B))]
            else:
                op = {198: lambda p, q: p == q, 454: lambda p, q: p >= q, 710: lambda p, q: p > q}[x10]
                r = [M32 if op(p, q) else 0 for p, q in zip(self.vf(A), self.vf(B))]
            self.setvw(D, r)
            if w & 0x400:
                self.setcrf(6, (8 if all(r) else 0) | (2 if not any(r) else 0))
            return
        raise Fault("vmx %x" % w)
