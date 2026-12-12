// Core PPU runtime: indirect-call dispatch, vector helpers, atomics, timebase.
#include "ppu.h"
#include "ppu_inline.h"
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

u8 *G;

extern const u32 ppu_func_addr[];
extern const ppu_fn ppu_func_ptr[];
extern const u32 ppu_func_count;

// HLE hook for imported functions / host-provided code (runtime/hle.c); returns 1 if handled.
int hle_call(PPUContext *c, u32 addr) __attribute__((weak));

static ppu_fn lookup(u32 addr) {
    u32 lo = 0, hi = ppu_func_count;
    while (lo < hi) {
        u32 mid = (lo + hi) / 2;
        if (ppu_func_addr[mid] < addr) lo = mid + 1;
        else hi = mid;
    }
    return lo < ppu_func_count && ppu_func_addr[lo] == addr ? ppu_func_ptr[lo] : NULL;
}

void ppu_call(PPUContext *c, u32 addr) {
    ppu_fn f = lookup(addr);
    if (f) { f(c); return; }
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
#ifdef _WIN32
u64 ppu_timebase(void) { return 0; }  // host test builds only
#else
u64 ppu_timebase(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (u64)ts.tv_sec * 79800000ull + (u64)ts.tv_nsec * 798ull / 10000ull;
}
#endif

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

// Reservations are emulated as compare-and-swap against the value seen by lwarx/ldarx.
int ppu_stwcx(PPUContext *c, u64 ea, u32 v) {
    if (c->reserve_addr != (u32)ea) return 0;
    c->reserve_addr = ~0ull;
    u32 *p = (u32 *)(G + (u32)ea);
    u32 expect = __builtin_bswap32((u32)c->reserve_val);
    return __atomic_compare_exchange_n(p, &expect, __builtin_bswap32(v), 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}

int ppu_stdcx(PPUContext *c, u64 ea, u64 v) {
    if (c->reserve_addr != (u32)ea) return 0;
    c->reserve_addr = ~0ull;
    u64 *p = (u64 *)(G + (u32)ea);
    u64 expect = __builtin_bswap64(c->reserve_val);
    return __atomic_compare_exchange_n(p, &expect, __builtin_bswap64(v), 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}
