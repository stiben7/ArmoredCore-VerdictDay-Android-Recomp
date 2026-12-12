// Cell SPU guest model used by recompiled SPU code (recomp/spu_gen.py).
//
// Registers: 128 x 128 bit, stored byte-reversed like PPU vectors (BE byte k = u8[15-k],
// BE word i = u32[3-i]); the preferred slot (BE word 0) is u32[3].
// Local store: 256 KB of raw big-endian bytes at s->ls.
#pragma once
#include "ppu.h"

typedef struct SPUContext {
    v128 r[128];
    u8 *ls;            // 256 KB local store
    u32 pc;            // where execution continues when an image function returns
    u32 base;          // load address offset of the running image (0 for tasks)
    u32 srr0;
    u32 status;        // 0 running, nonzero = stopped (set by the runtime)
    void *thread;      // runtime object (SPUThread)
} SPUContext;

#define LS_MASK 0x3FFF0u

static inline v128 ls_rdq(SPUContext *s, u32 a) { v128 x; memcpy(&x, s->ls + (a & LS_MASK), 16); return vrev(x); }
static inline void ls_wrq(SPUContext *s, u32 a, v128 x) { x = vrev(x); memcpy(s->ls + (a & LS_MASK), &x, 16); }
static inline u32 ls_rd32(SPUContext *s, u32 a) { u32 v; memcpy(&v, s->ls + (a & 0x3FFFC), 4); return __builtin_bswap32(v); }
static inline void ls_wr32(SPUContext *s, u32 a, u32 v) { v = __builtin_bswap32(v); memcpy(s->ls + (a & 0x3FFFC), &v, 4); }

static inline v128 v_pref(u32 x) { v128 t; memset(&t, 0, 16); t.u32[3] = x; return t; }
static inline v128 v_splat32(u32 x) { v128 t; for (int i = 0; i < 4; i++) t.u32[i] = x; return t; }

// runtime interface (runtime/spu_rt.c)
u32  spu_rdch(SPUContext *s, u32 ch);
u32  spu_rchcnt(SPUContext *s, u32 ch);
void spu_wrch(SPUContext *s, u32 ch, u32 v);
int  spu_stop(SPUContext *s, u32 code, u32 next_pc);   // nonzero: leave the image (s->pc set)
void spu_halt(SPUContext *s, u32 pc);
void spu_bad(SPUContext *s, u32 pc, u32 insn);

// ---- quadword helpers (host layout) ----
static inline v128 spu_shufb(v128 a, v128 b, v128 c) {
    u8 ab[32];
    memcpy(ab, &b, 16);
    memcpy(ab + 16, &a, 16);
    v128 t;
    for (int i = 0; i < 16; i++) {
        u8 x = c.u8[i];
        if (x & 0x80) t.u8[i] = (x & 0xE0) == 0xC0 ? 0xFF : (x & 0xE0) == 0xE0 ? 0x80 : 0x00;
        else t.u8[i] = ab[(~x) & 0x1F];
    }
    return t;
}
static inline v128 spu_rotqby(v128 a, u32 n) {  // rotate left by n bytes (BE)
    v128 t;
    n &= 15;
    for (int i = 0; i < 16; i++) t.u8[i] = a.u8[(i - n) & 15];
    return t;
}
static inline v128 spu_rotqmby(v128 a, u32 n) {  // shift right by n bytes (n = 0..31)
    v128 t;
    for (int i = 0; i < 16; i++) t.u8[i] = (i + n <= 15) ? a.u8[i + n] : 0;
    return t;
}
static inline v128 spu_shlqby(v128 a, u32 n) {  // shift left by n bytes (n = 0..31)
    v128 t;
    for (int i = 0; i < 16; i++) t.u8[i] = (u32)i >= n ? a.u8[i - n] : 0;
    return t;
}
static inline v128 spu_rotqbi(v128 a, u32 n) { n &= 7; v128 t; t.u128 = n ? (a.u128 << n) | (a.u128 >> (128 - n)) : a.u128; return t; }
static inline v128 spu_shlqbi(v128 a, u32 n) { v128 t; t.u128 = a.u128 << (n & 7); return t; }
static inline v128 spu_rotqmbi(v128 a, u32 n) { v128 t; t.u128 = a.u128 >> (n & 7); return t; }

static inline v128 spu_gen_ctrl(int size, u32 addr) {  // cbd/chd/cwd/cdd and the x forms
    v128 t;
    t.u64[0] = 0x18191A1B1C1D1E1Full;
    t.u64[1] = 0x1011121314151617ull;
    switch (size) {
    case 1: t.u8[~addr & 0xF] = 0x03; break;
    case 2: t.u16[(~addr & 0xE) >> 1] = 0x0203; break;
    case 4: t.u32[(~addr & 0xC) >> 2] = 0x00010203; break;
    default: t.u64[(~addr & 0x8) >> 3] = 0x0001020304050607ull; break;
    }
    return t;
}

static inline s32 spu_f2s(double f) {  // cflts saturation, NaN -> 0x7FFFFFFF like the SPU (NaN has no meaning there)
    if (f != f) return 0x7FFFFFFF;
    if (f >= 2147483648.0) return 0x7FFFFFFF;
    if (f <= -2147483648.0) return (s32)0x80000000;
    return (s32)f;
}
static inline u32 spu_f2u(double f) {
    if (f != f || f <= 0.0) return 0;
    if (f >= 4294967296.0) return 0xFFFFFFFF;
    return (u32)f;
}
