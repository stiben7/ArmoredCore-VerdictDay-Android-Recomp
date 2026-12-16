// Core PPU runtime: indirect-call dispatch, vector helpers, atomics, timebase.
#include "ppu.h"
#include "ppu_inline.h"
#include "platform.h"
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

u8 *G;

extern const u32 ppu_func_addr[];
extern const ppu_fn ppu_func_ptr[];
extern const u32 ppu_func_count;

// HLE hook for imported functions / host-provided code (runtime/hle.c); returns 1 if handled.
int hle_call(PPUContext *c, u32 addr) __attribute__((weak));

// recompiled system library (libspurs_jq), linked at a fixed address above the game
extern const u32 ppu_jq_func_addr[];
extern const ppu_fn ppu_jq_func_ptr[];
extern const u32 ppu_jq_func_count;

static ppu_fn find(const u32 *a, const ppu_fn *fn, u32 n, u32 addr) {
    u32 lo = 0, hi = n;
    while (lo < hi) {
        u32 mid = (lo + hi) / 2;
        if (a[mid] < addr) lo = mid + 1;
        else hi = mid;
    }
    return lo < n && a[lo] == addr ? fn[lo] : NULL;
}
static ppu_fn lookup(u32 addr) {
    ppu_fn f = find(ppu_func_addr, ppu_func_ptr, ppu_func_count, addr);
    return f ? f : find(ppu_jq_func_addr, ppu_jq_func_ptr, ppu_jq_func_count, addr);
}

// Debug trace ("trace" in the ACVD_CTL file): unique indirect calls of one thread with object, its vtable and result.
PPUContext *volatile g_trace_ctx;
static struct { u32 from, to, self, vt; u32 ret, depth, n; } tr[8192];
static u32 trn, trdepth;
static void ppu_trace_call(PPUContext *c, u32 addr, ppu_fn f) {
    u32 from = c->cia, self = (u32)c->r[3], vt = self >= 0x10000 && self < 0x40000000 ? rd32(self) : 0, i;
    for (i = 0; i < trn; i++) if (tr[i].from == from && tr[i].to == addr && tr[i].self == self) break;
    if (i == trn && trn < 8192) { trn++; tr[i].from = from; tr[i].to = addr; tr[i].self = self; tr[i].vt = vt; tr[i].depth = trdepth; tr[i].n = 0; }
    trdepth++;
    f(c);
    trdepth--;
    if (i < trn) { tr[i].ret = (u32)c->r[3]; tr[i].n++; }
}
void ppu_trace_dump(const char *path) {
    FILE *o = fopen(path, "w");
    if (!o) return;
    for (u32 i = 0; i < trn; i++) fprintf(o, "%u\t%x\t%x\t%x\t%x\t%x\t%u\n", tr[i].depth, tr[i].from, tr[i].to, tr[i].self, tr[i].vt, tr[i].ret, tr[i].n);
    fclose(o);
    trn = 0;
}

void ppu_call(PPUContext *c, u32 addr) {
    ppu_fn f = lookup(addr);
    if (f) {
        if (g_trace_ctx == c) ppu_trace_call(c, addr, f);
        else f(c);
        return;
    }
    if (hle_call && hle_call(c, addr)) return;
    fprintf(stderr, "[ppu] call to unknown address 0x%08x from 0x%08x (lr 0x%llx)\n",
            addr, c->cia, (unsigned long long)c->lr);
    abort();
}

void ppu_bad_jump(PPUContext *c, u32 from, u64 to) {
    fprintf(stderr, "[ppu] switch at 0x%08x jumped to unlisted target 0x%llx\n", from, (unsigned long long)to);
    abort();
}

void ppu_trap(PPUContext *c, u32 addr) {
    fprintf(stderr, "[ppu] trap at 0x%08x (lr 0x%llx)\n", addr, (unsigned long long)c->lr);
    abort();
}

void ppu_unimpl(PPUContext *c, u32 addr, u32 insn) {
    fprintf(stderr, "[ppu] unimplemented instruction %08x at 0x%08x\n", insn, addr);
    abort();
}

// Cell timebase runs at 79.8 MHz.
uint64_t plat_usec(void);
u64 ppu_timebase(void) { return plat_usec() * 798 / 10; }  // 79.8 MHz

double ppu_fres(double x) { return (double)(1.0f / (float)x); }
double ppu_frsqrte(double x) { return 1.0 / sqrt(x); }

// vperm: BE byte k of result = byte (c.B(k) & 31) of a||b (BE numbering).
v128 vperm(v128 a, v128 b, v128 c) {
    v128 d;
    for (int k = 0; k < 16; k++) {
        unsigned i = VB(c, k) & 31;
        VB(d, k) = i < 16 ? VB(a, i) : VB(b, i - 16);
    }
    return d;
}

v128 vec_lvsl(u32 ea) {
    v128 d;
    for (int k = 0; k < 16; k++) VB(d, k) = (u8)((ea & 15) + k);
    return d;
}

v128 vec_lvsr(u32 ea) {
    v128 d;
    for (int k = 0; k < 16; k++) VB(d, k) = (u8)(16 - (ea & 15) + k);
    return d;
}

// Cell lvlx: bytes from ea up to the next 16-byte boundary, placed at the left; rest zero.
v128 vec_lvlx(u32 ea) {
    v128 d = {0};
    unsigned n = 16 - (ea & 15);
    for (unsigned k = 0; k < n; k++) VB(d, k) = G[ea + k];
    return d;
}

// Cell lvrx: bytes from the aligned base up to ea, placed at the right; rest zero.
v128 vec_lvrx(u32 ea) {
    v128 d = {0};
    unsigned n = ea & 15;
    u32 base = ea & ~15u;
    for (unsigned k = 0; k < n; k++) VB(d, 16 - n + k) = G[base + k];
    return d;
}

void vec_stvlx(u32 ea, v128 v) {
    unsigned n = 16 - (ea & 15);
    for (unsigned k = 0; k < n; k++) G[ea + k] = VB(v, k);
}

void vec_stvrx(u32 ea, v128 v) {
    unsigned n = ea & 15;
    u32 base = ea & ~15u;
    for (unsigned k = 0; k < n; k++) G[base + k] = VB(v, 16 - n + k);
}

// Reservations: the line's version must be the one lwarx/ldarx saw, and (for plain stores, which do not change the
// version) the word itself must still hold the same value.
u32 line_ver[4096];
void line_wait(void) { plat_yield(); }
int ppu_stwcx(PPUContext *c, u64 ea, u32 v) {
    if (c->reserve_addr != (u32)ea) return 0;
    c->reserve_addr = ~0ull;
    u32 *p = (u32 *)(G + (u32)ea);
    u32 expect = __builtin_bswap32((u32)c->reserve_val);
    if (!line_try((u32)ea, c->reserve_ver)) return 0;
    int ok = __atomic_compare_exchange_n(p, &expect, __builtin_bswap32(v), 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    line_done((u32)ea);
    return ok;
}

int ppu_stdcx(PPUContext *c, u64 ea, u64 v) {
    if (c->reserve_addr != (u32)ea) return 0;
    c->reserve_addr = ~0ull;
    u64 *p = (u64 *)(G + (u32)ea);
    u64 expect = __builtin_bswap64(c->reserve_val);
    if (!line_try((u32)ea, c->reserve_ver)) return 0;
    int ok = __atomic_compare_exchange_n(p, &expect, __builtin_bswap64(v), 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    line_done((u32)ea);
    return ok;
}
