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
    u32 probe;         // written when an image function returns (see spu_gen.py)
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

// ---- vector helpers for generated code ----
// Generated functions work on a private copy of the register file (`vq r[128]`), so local store writes cannot alias it.
// Element i of a vector is the same as u32[i] etc. of v128 (host layout: BE lane 0 is the last element).
#ifdef __aarch64__
#include <arm_neon.h>
#endif
typedef u32 vq __attribute__((vector_size(16), may_alias));
typedef u8 vu8 __attribute__((vector_size(16), may_alias));
typedef s8 vs8 __attribute__((vector_size(16), may_alias));
typedef u16 vu16 __attribute__((vector_size(16), may_alias));
typedef s16 vs16 __attribute__((vector_size(16), may_alias));
typedef s32 vs32 __attribute__((vector_size(16), may_alias));
typedef u64 vu64 __attribute__((vector_size(16), may_alias));
typedef s64 vs64 __attribute__((vector_size(16), may_alias));
typedef float vf32 __attribute__((vector_size(16), may_alias));
typedef double vf64 __attribute__((vector_size(16), may_alias));
#define SPU_INL static inline __attribute__((always_inline))

SPU_INL vq q_of(v128 x) { vq t; memcpy(&t, &x, 16); return t; }
SPU_INL v128 v_of(vq x) { v128 t; memcpy(&t, &x, 16); return t; }
SPU_INL vq q_w(u32 x) { return (vq){x, x, x, x}; }
SPU_INL vq q_h(u16 x) { return (vq)(vu16){x, x, x, x, x, x, x, x}; }
SPU_INL vq q_b(u8 x) { return (vq)(vu8){x, x, x, x, x, x, x, x, x, x, x, x, x, x, x, x}; }
SPU_INL vf32 q_f(float x) { return (vf32){x, x, x, x}; }
SPU_INL vq q_pref(u32 x) { return (vq){0, 0, 0, x}; }
SPU_INL vu8 q_iota(void) { return (vu8){0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15}; }

SPU_INL vq q_rev(vq x) {
    vu8 b = (vu8)x;
    return (vq)__builtin_shufflevector(b, b, 15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0);
}
SPU_INL vq q_ld(const u8 *ls, u32 a) { vq x; memcpy(&x, ls + (a & LS_MASK), 16); return q_rev(x); }
SPU_INL void q_st(u8 *ls, u32 a, vq x) { x = q_rev(x); memcpy(ls + (a & LS_MASK), &x, 16); }

// bytes of x picked by idx; indices 16..127 give 0 when used through q_tbl0, idx must be 0..15 for q_tbl
SPU_INL vu8 q_tbl(vu8 x, vu8 idx) {
#ifdef __aarch64__
    return (vu8)vqtbl1q_u8((uint8x16_t)x, (uint8x16_t)idx);
#elif defined(__SSSE3__)
    typedef char v16c __attribute__((vector_size(16)));
    return (vu8)__builtin_ia32_pshufb128((v16c)x, (v16c)idx);
#else
    vu8 t; for (int i = 0; i < 16; i++) t[i] = x[idx[i] & 15]; return t;
#endif
}
SPU_INL vu8 q_tbl0(vu8 x, vu8 idx) { return q_tbl(x, idx & 15) & (vu8)(idx < 16); }

SPU_INL vq q_shufb(vq a, vq b, vq cc) {
    vu8 c = (vu8)cc;
#ifdef __aarch64__
    uint8x16x2_t ab = {{(uint8x16_t)b, (uint8x16_t)a}};
    vu8 t = (vu8)vqtbl2q_u8(ab, (uint8x16_t)((c ^ 0x1F) & 0x9F));     // selectors with bit 7 are out of range: 0
#else
    vu8 x = (c ^ 0x1F) & 0x1F, hi = (vu8)(x > 15), t = (q_tbl((vu8)a, x & 15) & hi) | (q_tbl((vu8)b, x & 15) & ~hi);
    t &= (vu8)(c < 0x80);
#endif
    return (vq)(t | ((vu8)(c >= 0xC0) & ~((vu8)(c >= 0xE0) & 0x7F)));  // 110xxxxx: FF, 111xxxxx: 80
}
SPU_INL vu8 q_bsplat(u32 n) { return (vu8)q_b((u8)n); }
SPU_INL vq q_rotqby(vq a, u32 n) { return (vq)q_tbl((vu8)a, (q_iota() - q_bsplat(n)) & 15); }     // rotate left by n bytes (BE)
SPU_INL vq q_rotqmby(vq a, u32 n) { return (vq)q_tbl0((vu8)a, q_iota() + q_bsplat(n)); }           // shift right, n = 0..31
SPU_INL vq q_shlqby(vq a, u32 n) { return (vq)q_tbl0((vu8)a, q_iota() - q_bsplat(n)); }            // shift left, n = 0..31
SPU_INL vq q_rotqbi(vq a, u32 n) { n &= 7; u128 x = (u128)a; return n ? (vq)((x << n) | (x >> (128 - n))) : a; }
SPU_INL vq q_shlqbi(vq a, u32 n) { return (vq)((u128)a << (n & 7)); }
SPU_INL vq q_rotqmbi(vq a, u32 n) { return (vq)((u128)a >> (n & 7)); }

SPU_INL vq q_gen_ctrl(u32 size, u32 addr) {  // cbd/chd/cwd/cdd and the x forms
    vu8 base = (vu8)(vu64){0x18191A1B1C1D1E1Full, 0x1011121314151617ull};
    vu8 val = (vu8)(size == 1 ? (vu64){0x0303030303030303ull, 0x0303030303030303ull}
                  : size == 2 ? (vu64){0x0203020302030203ull, 0x0203020302030203ull}
                  : size == 4 ? (vu64){0x0001020300010203ull, 0x0001020300010203ull}
                              : (vu64){0x0001020304050607ull, 0x0001020304050607ull});
    vu8 m = (vu8)((q_iota() & (u8)(16 - size)) == q_bsplat(~addr & (16 - size)));
    return (vq)((val & m) | (base & ~m));
}

// shifts by a per-lane count that may reach or pass the lane width
SPU_INL vq q_rotw(vq a, vq n) { return a << (n & 31) | a >> (-n & 31); }
SPU_INL vq q_shlw(vq a, vq n) { n &= 63; return a << (n & 31) & (vq)(n < 32); }
SPU_INL vq q_shrw(vq a, vq n) { n &= 63; return a >> (n & 31) & (vq)(n < 32); }
SPU_INL vq q_sraw(vq a, vq n) { n &= 63; return (vq)((vs32)a >> (vs32)((n | (vq)(n > 31)) & 31)); }
SPU_INL vq q_roth(vq a, vq b) { vu16 x = (vu16)a, n = (vu16)b; return (vq)(x << (n & 15) | x >> (-n & 15)); }
SPU_INL vq q_shlh(vq a, vq b) { vu16 x = (vu16)a, n = (vu16)b & 31; return (vq)(x << (n & 15) & (vu16)(n < 16)); }
SPU_INL vq q_shrh(vq a, vq b) { vu16 x = (vu16)a, n = (vu16)b & 31; return (vq)(x >> (n & 15) & (vu16)(n < 16)); }
SPU_INL vq q_srah(vq a, vq b) { vu16 n = (vu16)b & 31; return (vq)((vs16)a >> (vs16)((n | (vu16)(n > 15)) & 15)); }

// signed / unsigned low and high halfword of each word
SPU_INL vs32 q_lo(vq a) { return (vs32)(a << 16) >> 16; }
SPU_INL vs32 q_hi(vq a) { return (vs32)a >> 16; }

SPU_INL u32 q_gb(vq a) { a &= 1; return a[0] | a[1] << 1 | a[2] << 2 | a[3] << 3; }
SPU_INL u32 q_gbb(vq a) {
    vu64 x = (vu64)((vu8)a & 1) * 0x0102040810204080ull;
    return (u32)(x[0] >> 56) | (u32)(x[1] >> 56) << 8;
}
SPU_INL u32 q_gbh(vq a) {   // bytes 0, 2, 4, ... hold the bits
    u32 b = q_gbb((vq)((vu16)a & 1));
    b = (b | b >> 1) & 0x3333; b = (b | b >> 2) & 0x0F0F; return (b | b >> 4) & 0xFF;
}
SPU_INL vq q_fsm(u32 x) { return (vq)((q_w(x) & (vq){1, 2, 4, 8}) != 0); }
SPU_INL vq q_fsmh(u32 x) { return (vq)(((vu16)q_h((u16)x) & (vu16){1, 2, 4, 8, 16, 32, 64, 128}) != 0); }
SPU_INL vq q_fsmb(u32 x) {
    vu64 t = {(x & 255) * 0x0101010101010101ull, (x >> 8 & 255) * 0x0101010101010101ull};
    return (vq)(((vu8)t & (vu8)(vu64){0x8040201008040201ull, 0x8040201008040201ull}) != 0);
}
SPU_INL vq q_orx(vq a) { vu64 x = (vu64)a; u64 y = x[0] | x[1]; return q_pref((u32)y | (u32)(y >> 32)); }

// single precision. The SPU has no infinities or NaNs: a division by zero gives the largest number, so that 0 * (1/0) is 0.
SPU_INL vf32 q_fma(vf32 a, vf32 b, vf32 c) {   // a * b + c
#ifdef __aarch64__
    return (vf32)vfmaq_f32((float32x4_t)c, (float32x4_t)a, (float32x4_t)b);
#else
    return a * b + c;
#endif
}
SPU_INL vq q_abs(vq a) { return a & 0x7FFFFFFF; }
// SPU single precision has no infinity and no NaN: exponent 255 is an ordinary binade, results that are too large become
// 0x7FFFFFFF, and 0 times anything is 0. Games rely on it: EdgeGeometry multiplies and subtracts masks (0xFFFFFFFF) in the
// float unit. Any such operand gives an infinity or a NaN on the host, so only results are checked and then redone exactly.
static __attribute__((noinline, unused, cold)) vq q_fslow(vq a, vq b, vq c) {   // a * b + c
    vq r;
    for (int i = 0; i < 4; i++) {
        u32 w[3] = {a[i], b[i], c[i]};
        double d[3];
        for (int k = 0; k < 3; k++) {
            u64 x = (u64)(w[k] >> 31) << 63;
            if (w[k] & 0x7F800000) x |= ((u64)((w[k] >> 23 & 255) + 896) << 52) | ((u64)(w[k] & 0x7FFFFF) << 29);
            memcpy(&d[k], &x, 8);
        }
        double v = d[0] * d[1] + d[2];
        u64 x;
        memcpy(&x, &v, 8);
        int e = (int)(x >> 52 & 2047) - 896;
        r[i] = e <= 0 ? 0 : (u32)(x >> 63) << 31 | (e > 255 ? 0x7FFFFFFF : (u32)e << 23 | (u32)(x >> 29 & 0x7FFFFF));
    }
    return r;
}
SPU_INL int q_fodd(vq r) {
#ifdef __aarch64__
    return __builtin_expect(vmaxvq_u32((uint32x4_t)(r & 0x7FFFFFFFu)) >= 0x7F800000u, 0);
#else
    return __builtin_expect(__builtin_ia32_movmskps((vf32)((r & 0x7F800000u) == 0x7F800000u)), 0);
#endif
}
#define Q_ONE ((vq){0x3F800000u, 0x3F800000u, 0x3F800000u, 0x3F800000u})
#define Q_SGN 0x80000000u
SPU_INL vq q_fadd(vq a, vq b) { vq r = (vq)((vf32)a + (vf32)b); return q_fodd(r) ? q_fslow(a, Q_ONE, b) : r; }
SPU_INL vq q_fsub(vq a, vq b) { vq r = (vq)((vf32)a - (vf32)b); return q_fodd(r) ? q_fslow(b ^ Q_SGN, Q_ONE, a) : r; }
SPU_INL vq q_fmul(vq a, vq b) { vq r = (vq)((vf32)a * (vf32)b); return q_fodd(r) ? q_fslow(a, b, b & 0u) : r; }
SPU_INL vq q_fmadd(vq a, vq b, vq c) { vq r = (vq)q_fma((vf32)a, (vf32)b, (vf32)c); return q_fodd(r) ? q_fslow(a, b, c) : r; }
SPU_INL vq q_fesd(vq a) {
    vu64 r = (vu64)(vf64){((vf32)a)[1], ((vf32)a)[3]};
    if (q_fodd(a)) for (int i = 0; i < 2; i++) if ((a[2 * i + 1] & 0x7F800000) == 0x7F800000)
        r[i] = (u64)(a[2 * i + 1] >> 31) << 63 | 1151ull << 52 | (u64)(a[2 * i + 1] & 0x7FFFFF) << 29;
    return (vq)r;
}
SPU_INL vq q_ford(vq a) { vq m = (vq)((vs32)a >> 31); return ((a & 0x7FFFFFFFu) ^ m) - m; }   // same order as the floats, as integers
SPU_INL vq q_fgt(vq a, vq b) { return (vq)((vs32)q_ford(a) > (vs32)q_ford(b)); }
SPU_INL vq q_feq(vq a, vq b) { return (vq)(q_ford(a) == q_ford(b)); }
SPU_INL vq q_fclamp(vq a) {   // exponent 255 -> largest host number
    vq m = a & 0x7FFFFFFFu, big = (vq)((vs32)m > 0x7F7FFFFF);
    return (a & 0x80000000u) | (m & ~big) | (big & 0x7F7FFFFFu);
}
SPU_INL vq q_fin(vf32 x) {
    vq m = (vq)x, big = (vq)(q_abs(m) >= 0x7F800000);
    return (m & ~big) | (((m & 0x80000000u) | 0x7F7FFFFF) & big);
}
SPU_INL vq q_frest(vq a) { return q_fin(1.0f / (vf32)q_fclamp(a)); }
SPU_INL vq q_frsqest(vq a) { vf32 x = (vf32)q_fclamp(q_abs(a)); vf32 y = {sqrtf(x[0]), sqrtf(x[1]), sqrtf(x[2]), sqrtf(x[3])}; return q_fin(1.0f / y); }
SPU_INL vq q_f2s(vq q, float k) {
    vf32 x = (vf32)q_fclamp(q) * k;
#ifdef __aarch64__
    return (vq)vcvtq_s32_f32((float32x4_t)x) & (vq)(x == x) | ((vq)(x != x) & 0x7FFFFFFF);
#else
    vq t;
    for (int i = 0; i < 4; i++) t[i] = !(x[i] < 2147483648.0f) ? 0x7FFFFFFFu : x[i] <= -2147483648.0f ? 0x80000000u : (u32)(s32)x[i];
    return t;
#endif
}
SPU_INL vq q_f2u(vq q, float k) {
    vf32 x = (vf32)q_fclamp(q) * k;
#ifdef __aarch64__
    return (vq)vcvtq_u32_f32((float32x4_t)x);
#else
    vq t;
    for (int i = 0; i < 4; i++) t[i] = !(x[i] > 0) ? 0 : x[i] >= 4294967296.0f ? ~0u : (u32)x[i];
    return t;
#endif
}
