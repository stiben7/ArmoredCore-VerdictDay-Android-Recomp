#!/usr/bin/env python3
"""Differential test: reference interpreter (tests/ppcref.py) vs recompiled C on the PC host.

usage: python tests/difftest.py game/EBOOT.elf [n_functions] [seed] [--only addr,...]

Picks random leaf functions (no calls, syscalls, traps, Cell-only or estimate instructions),
runs each on a few random register/memory states in both, and compares GPRs, FPRs, VRs, CR,
CA, CTR and every page of writable memory.
"""
import os
import random
import struct
import subprocess
import sys
import zlib

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "recomp"))
import ppu_gen as P  # noqa: E402
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import ppcref as R  # noqa: E402

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
STACK_BASE, STACK_SIZE = 0x30000000, 0x10000
SCR_BASE, SCR_SIZE = 0x40000000, 0x100000
TRAMP = 0x50000000
VEC = 0x60000000
MAGIC = TRAMP + 0x2000

REJECT_X31 = {519, 551, 647, 679, 775, 807, 903, 935, 20, 84, 150, 214, 4, 68, 371}
FPVEC_X31 = {535, 567, 599, 631, 663, 695, 727, 759, 983, 103, 359, 7, 39, 71, 231, 487, 135, 167, 199, 6, 38}
REJECT_VX = {266, 330, 394, 458}  # vrefp, vrsqrtefp, vexptefp, vlogefp: estimates differ


def leaf_ok(img, word, start, starts, toc):
    addrs, labels, tables, unres = P.build_function(img, word, start, starts, toc)
    if not addrs or len(addrs) > 600 or unres:
        return False
    aset = set(addrs)
    for a in addrs:
        w = word(a)
        k, t = P.flow(a, w)
        if k not in ("normal", "jump", "cjump", "ret", "cret"):
            return False
        if k in ("jump", "cjump") and (t not in aset):
            return False
        if k not in ("jump", "ret") and a + 4 not in aset and k != "jumpind":
            if a + 4 in starts:
                return False
        op = w >> 26
        if op in (0, 2, 3, 17):
            return False
        if op == 31 and (w >> 1) & 0x3FF in REJECT_X31:
            return False
        if op == 31 and (w >> 1) & 0x3FF == 339 and (((w >> 16) & 31) | (((w >> 11) & 31) << 5)) in (268, 269):
            return False
        if op == 4 and (w & 0x7FF) in REJECT_VX:
            return False
        if op == 59 and (w >> 1) & 31 == 24:
            return False
        if op == 63 and (w >> 1) & 31 == 26:
            return False
    return True


def asm_tramp():
    lvx = lambda v: (31 << 26) | (v << 21) | (0 << 16) | (11 << 11) | (103 << 1)
    stvx = lambda v: (31 << 26) | (v << 21) | (0 << 16) | (11 << 11) | (231 << 1)
    addi11 = (14 << 26) | (11 << 21) | (11 << 16) | 16
    lis11 = (15 << 26) | (11 << 21) | 0x6000
    ori11 = (24 << 26) | (11 << 21) | (11 << 16) | 0x1000
    pro = [lis11] + sum([[lvx(i), addi11] for i in range(32)], [])
    epi = [lis11, ori11] + sum([[stvx(i), addi11] for i in range(32)], [])
    return pro, epi


def make_scratch(rng):
    out = bytearray(SCR_SIZE)
    for o in range(0, SCR_SIZE, 4):
        r = rng.random()
        if r < 0.4:
            v = SCR_BASE + rng.randrange(0, SCR_SIZE // 2, 16)
        elif r < 0.7:
            v = rng.randrange(0, 256)
        else:
            v = struct.unpack(">I", struct.pack(">f", rng.uniform(-100, 100)))[0]
        struct.pack_into(">I", out, o, v)
    return bytes(out)


def rand_case(rng, fa, toc):
    r = [0] * 32
    for i in range(32):
        r[i] = SCR_BASE + rng.randrange(0, SCR_SIZE // 2, 16)
    mode = rng.randrange(3)
    for i in range(4, 11):
        if mode == 1:
            r[i] = rng.randrange(0, 16)
        elif mode == 2:
            r[i] = rng.choice([rng.randrange(0, 1 << 32), rng.randrange(0, 100), SCR_BASE + rng.randrange(0, SCR_SIZE // 2, 4)])
    r[0] = rng.randrange(0, 1 << 64)
    r[1] = STACK_BASE + 0xF000
    r[2] = toc
    f = [struct.unpack("<Q", struct.pack("<d", rng.uniform(-1000, 1000)))[0] for _ in range(32)]
    v = [struct.pack(">4f", *[rng.uniform(-100, 100) for _ in range(4)]) if rng.random() < 0.6
         else bytes(rng.randrange(256) for _ in range(16)) for _ in range(32)]
    cr = rng.randrange(0, 1 << 32)
    ca = rng.randrange(2)
    ctr = rng.randrange(0, 64)
    return dict(fa=fa, r=r, f=f, v=v, cr=cr, ca=ca, lr=MAGIC, ctr=ctr)


def pack_case(c):
    b = struct.pack("<I", c["fa"]) + struct.pack("<32Q", *c["r"]) + struct.pack("<32Q", *c["f"])
    b += b"".join(c["v"]) + struct.pack("<IBQQ", c["cr"], c["ca"], c["lr"], c["ctr"])
    return b


class Emu:
    """Reference run on tests/ppcref.py (independent Python interpreter)."""

    def __init__(self, img, scratch):
        self.scratch = scratch
        self.regions = []
        for (va, off, fsz, msz, fl) in img.segs:
            lo = va & ~0xFFF
            hi = (va + msz + 0xFFF) & ~0xFFF
            init = bytearray(hi - lo)
            init[va - lo:va - lo + fsz] = img.raw[off:off + fsz]
            self.regions.append((lo, bytes(init)))
        self.mem = None

    def run(self, c):
        mem = R.Mem()
        for lo, init in self.regions:
            mem.add(lo, init)
        mem.add(STACK_BASE, bytes(STACK_SIZE))
        mem.add(SCR_BASE, self.scratch)
        cpu = R.CPU(mem)
        cpu.gpr = list(c["r"])
        cpu.fpr = list(c["f"])
        cpu.vr = list(c["v"])
        cpu.cr, cpu.ca, cpu.lr, cpu.ctr = c["cr"], c["ca"], c["lr"], c["ctr"]
        cpu.run(c["fa"], MAGIC)
        self.mem = mem
        out = dict(r=list(cpu.gpr), f=list(cpu.fpr), v=list(cpu.vr), cr=cpu.cr, ca=cpu.ca, ctr=cpu.ctr)
        pages = []
        for base, buf in mem.regions:
            m = bytes(buf)
            pages += [zlib.crc32(m[o:o + 0x1000]) for o in range(0, len(m), 0x1000)]
        out["pages"] = pages
        return out


def isnan64(u):
    return (u >> 52) & 0x7FF == 0x7FF and u & ((1 << 52) - 1)


def vec_eq(a, b):
    if a == b:
        return True
    for i in range(4):
        x, y = a[4 * i:4 * i + 4], b[4 * i:4 * i + 4]
        if x == y:
            continue
        ux, uy = struct.unpack(">I", x)[0], struct.unpack(">I", y)[0]
        if (ux >> 23) & 0xFF == 0xFF and ux & 0x7FFFFF and (uy >> 23) & 0xFF == 0xFF and uy & 0x7FFFFF:
            continue  # both NaN
        return False
    return True


def main():
    elf = sys.argv[1]
    nfun = int(sys.argv[2]) if len(sys.argv) > 2 else 200
    seed = int(sys.argv[3]) if len(sys.argv) > 3 else 1
    only = None
    if "--only" in sys.argv:
        only = [int(x, 16) for x in sys.argv[sys.argv.index("--only") + 1].split(",")]
    rng = random.Random(seed)
    img = P.Image(elf)
    starts, opd, main_toc, word = P.discover(img)
    if only:
        funcs = only
    else:
        cand = sorted(starts)
        rng.shuffle(cand)
        funcs = []
        for s in cand:
            if leaf_ok(img, word, s, starts, opd.get(s, main_toc)):
                funcs.append(s)
                if len(funcs) >= nfun:
                    break
    print("%d leaf functions" % len(funcs), flush=True)
    gen = os.path.join(ROOT, "build", "dt_gen")
    subprocess.check_call([sys.executable, "-P", os.path.join(ROOT, "recomp", "ppu_gen.py"), elf, gen,
                           "--only", ",".join("%x" % f for f in sorted(funcs))], stdout=subprocess.DEVNULL)
    exe = os.path.join(ROOT, "build", "difftest.exe")
    srcs = [os.path.join(gen, x.strip()) for x in open(os.path.join(gen, "files.txt")) if x.strip()]
    subprocess.check_call(["bash", os.path.join(ROOT, "tests", "hostcc.sh"), exe,
                           os.path.join(ROOT, "tests", "difftest_main.c"), os.path.join(ROOT, "runtime", "ppu_core.c"),
                           os.path.join(gen, "ppu_table.c")] + srcs +
                          ["-I" + os.path.join(ROOT, "runtime"), "-I" + gen])
    scratch = make_scratch(rng)
    emu = Emu(img, scratch)
    cases, ref = [], []
    skipped = 0
    reasons = {}
    for fa in funcs:
        for k in range(3):
            c = rand_case(rng, fa, opd.get(fa, main_toc))
            try:
                ref.append(emu.run(c))
                cases.append(c)
            except R.Fault as ex:
                skipped += 1
                why = str(ex).split(" 0x")[0]
                reasons[why] = reasons.get(why, 0) + 1
    print("%d cases (%d skipped: %s)" % (len(cases), skipped, sorted(reasons.items(), key=lambda x: -x[1])[:8]), flush=True)
    cpath = os.path.join(ROOT, "build", "dt_cases.bin")
    rpath = os.path.join(ROOT, "build", "dt_results.bin")
    with open(cpath, "wb") as f:
        f.write(scratch)
        for c in cases:
            f.write(pack_case(c))
    p = subprocess.run([exe, elf, cpath, rpath])
    if os.environ.get("DT_DUMP") and cases:
        emu.run(cases[-1])
        open(os.environ["DT_DUMP"] + ".emu", "wb").write(bytes(emu.mem.rd(SCR_BASE, SCR_SIZE)) + bytes(emu.mem.rd(STACK_BASE, STACK_SIZE)))
    data = open(rpath, "rb").read()
    npages = len(ref[0]["pages"]) if ref else 0
    rec = 4 + 256 + 256 + 512 + 4 + 1 + 8 + 8 * npages
    nres = len(data) // rec
    if p.returncode != 0:
        print("host exited with %d after %d cases (crash in case %d, func 0x%x)" % (
            p.returncode, nres, nres, cases[nres]["fa"] if nres < len(cases) else 0))
    bad = {}
    for i in range(nres):
        o = i * rec
        fa = struct.unpack_from("<I", data, o)[0]
        r = struct.unpack_from("<32Q", data, o + 4)
        fr = struct.unpack_from("<32Q", data, o + 260)
        v = [data[o + 516 + 16 * k:o + 532 + 16 * k] for k in range(32)]
        cr, ca, ctr = struct.unpack_from("<IBQ", data, o + 1028)
        pages = struct.unpack_from("<%dQ" % npages, data, o + 1041)
        e = ref[i]
        c_in = cases[i]["f"]
        diffs = []
        for k in range(32):
            if r[k] != e["r"][k]:
                diffs.append("r%d host %x emu %x" % (k, r[k], e["r"][k]))
            if fr[k] != e["f"][k] and not (isnan64(fr[k]) and isnan64(e["f"][k])):
                diffs.append("f%d host %x emu %x" % (k, fr[k], e["f"][k]))
            if not vec_eq(v[k], e["v"][k]):
                diffs.append("v%d host %s emu %s" % (k, v[k].hex(), e["v"][k].hex()))
        if cr != e["cr"]:
            diffs.append("cr host %08x emu %08x" % (cr, e["cr"]))
        if ca != e["ca"]:
            diffs.append("ca host %d emu %d" % (ca, e["ca"]))
        if ctr != e["ctr"]:
            diffs.append("ctr host %x emu %x" % (ctr, e["ctr"]))
        pd = [k for k in range(npages) if pages[k] != e["pages"][k]]
        if pd:
            diffs.append("%d memory pages differ (first index %d)" % (len(pd), pd[0]))
        if diffs:
            bad.setdefault(fa, []).append(diffs)
    ok = len({c["fa"] for c in cases[:nres]}) - len(bad)
    print("functions: %d pass, %d fail" % (ok, len(bad)))
    for fa, lst in sorted(bad.items()):
        print("  0x%08x: %s" % (fa, "; ".join(lst[0][:4])))


if __name__ == "__main__":
    main()
