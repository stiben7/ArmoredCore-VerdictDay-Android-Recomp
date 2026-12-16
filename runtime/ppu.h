// Cell PPU guest model used by recompiled code.
//
// Guest memory: 32-bit big-endian address space at host pointer G (4 GB reservation).
// Vectors: stored byte-reversed, so BE byte k = u8[15-k], BE halfword j = u16[7-j],
// BE word i = u32[3-i]. lvx/stvx reverse all 16 bytes; lane-wise math needs no index care.
// CR fields: one byte each, LT=8 GT=4 EQ=2 SO=1 (same as the 4-bit field value).
#pragma once
#include <stdint.h>
#include <string.h>
#include <math.h>

typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef uint64_t u64;
typedef int8_t s8; typedef int16_t s16; typedef int32_t s32; typedef int64_t s64;
typedef unsigned __int128 u128; typedef __int128 s128;

typedef union {
    u8 u8[16]; s8 s8[16]; u16 u16[8]; s16 s16[8]; u32 u32[4]; s32 s32[4];
    u64 u64[2]; s64 s64[2]; float f32[4]; double f64[2]; u128 u128;
} v128;

typedef union { double f; u64 u; s64 s; } fpr_t;

typedef struct PPUContext {
    u64 r[32];
    fpr_t f[32];
    v128 v[32];
    u64 lr, ctr;
    u8 cr[8];
    u8 xer_so, xer_ov, xer_ca, xer_cnt;
    u32 fpscr;
    u32 vscr;
    u32 vrsave;
    u32 cia;              // last call/indirect site, for diagnostics
    u64 reserve_addr;     // lwarx/ldarx reservation
    u64 reserve_val;
    u32 reserve_ver;      // version of the reserved 128-byte line, see line_ver
    void *thread;         // host thread object
} PPUContext;

typedef void (*ppu_fn)(PPUContext *);

extern u8 *G;   // guest memory base

// ---- memory ----
#define EA(x) ((u32)(x))
static inline u8  rd8 (u64 a) { return G[EA(a)]; }
static inline u16 rd16(u64 a) { u16 v; memcpy(&v, G + EA(a), 2); return __builtin_bswap16(v); }
static inline u32 rd32(u64 a) { u32 v; memcpy(&v, G + EA(a), 4); return __builtin_bswap32(v); }
static inline u64 rd64(u64 a) { u64 v; memcpy(&v, G + EA(a), 8); return __builtin_bswap64(v); }
static inline void wr8 (u64 a, u8 v)  { G[EA(a)] = v; }
static inline void wr16(u64 a, u16 v) { v = __builtin_bswap16(v); memcpy(G + EA(a), &v, 2); }
static inline void wr32(u64 a, u32 v) { v = __builtin_bswap32(v); memcpy(G + EA(a), &v, 4); }
static inline void wr64(u64 a, u64 v) { v = __builtin_bswap64(v); memcpy(G + EA(a), &v, 8); }
static inline float  rdf32(u64 a) { u32 v = rd32(a); float f; memcpy(&f, &v, 4); return f; }
static inline double rdf64(u64 a) { u64 v = rd64(a); double f; memcpy(&f, &v, 8); return f; }
static inline void wrf32(u64 a, float f)  { u32 v; memcpy(&v, &f, 4); wr32(a, v); }
static inline void wrf64(u64 a, double f) { u64 v; memcpy(&v, &f, 8); wr64(a, v); }

static inline v128 vrev(v128 x) {
    v128 r;
    for (int i = 0; i < 16; i++) r.u8[i] = x.u8[15 - i];
    return r;
}
static inline v128 rdv(u64 a) { v128 x; memcpy(&x, G + (EA(a) & ~15u), 16); return vrev(x); }
static inline void wrv(u64 a, v128 x) { x = vrev(x); memcpy(G + (EA(a) & ~15u), &x, 16); }

#define VB(x, k) ((x).u8[15 - (k)])
#define VH(x, j) ((x).u16[7 - (j)])
#define VW(x, i) ((x).u32[3 - (i)])
#define VF(x, i) ((x).f32[3 - (i)])

// ---- condition register ----
static inline u8 cmp_s(s64 a, s64 b, u8 so) { return (a < b ? 8 : a > b ? 4 : 2) | so; }
static inline u8 cmp_u(u64 a, u64 b, u8 so) { return (a < b ? 8 : a > b ? 4 : 2) | so; }
static inline u8 cmp_f(double a, double b) {
    if (a < b) return 8; if (a > b) return 4; if (a == b) return 2; return 1;
}
static inline u32 cr_get(PPUContext *c) {
    u32 v = 0;
    for (int i = 0; i < 8; i++) v |= (u32)(c->cr[i] & 15) << (28 - 4 * i);
    return v;
}
static inline void cr_set(PPUContext *c, u32 v, u32 fxm) {
    for (int i = 0; i < 8; i++)
        if (fxm & (0x80 >> i)) c->cr[i] = (v >> (28 - 4 * i)) & 15;
}
#define CRBIT(c, bi) (((c)->cr[(bi) >> 2] >> (3 - ((bi) & 3))) & 1)
#define CRSET(c, bi, val) ((c)->cr[(bi) >> 2] = ((c)->cr[(bi) >> 2] & ~(8 >> ((bi) & 3))) | ((val) ? (8 >> ((bi) & 3)) : 0))

static inline u64 rotl64(u64 x, unsigned n) { n &= 63; return n ? (x << n) | (x >> (64 - n)) : x; }
static inline u64 rotl32d(u64 x, unsigned n) { u64 t = (u32)x; t |= t << 32; return rotl64(t, n & 31); }

// ---- runtime entry points (runtime/*.c) ----
void ppu_call(PPUContext *c, u32 addr);                 // indirect call / tail call by address
void ppu_syscall(PPUContext *c);                        // sc (r11 = number)
void ppu_trap(PPUContext *c, u32 addr);
void ppu_unimpl(PPUContext *c, u32 addr, u32 insn);
void ppu_bad_jump(PPUContext *c, u32 from, u64 to);
u64  ppu_timebase(void);
double ppu_fres(double x);
double ppu_frsqrte(double x);
v128 vperm(v128 a, v128 b, v128 c);
v128 vec_lvsl(u32 ea);
v128 vec_lvsr(u32 ea);
v128 vec_lvlx(u32 ea);
v128 vec_lvrx(u32 ea);
void vec_stvlx(u32 ea, v128 v);
void vec_stvrx(u32 ea, v128 v);
// Atomic operations of PPU and SPU act on whole 128-byte lines: a conditional store fails when anything in the line
// changed, also next to the word itself (firmware queues read neighbouring fields between ldarx and stdcx).
// Each line has a version (shared by lines with the same hash): odd while a writer is busy, +2 per atomic write.
extern u32 line_ver[4096];
#define LINE_VER(ea) (&line_ver[((u32)(ea) >> 7) & 4095])
void line_wait(void);
static inline u32 line_begin(u32 ea) {
    u32 v;
    while ((v = __atomic_load_n(LINE_VER(ea), __ATOMIC_ACQUIRE)) & 1) line_wait();
    return v;
}
static inline int line_try(u32 ea, u32 v) {   // takes the line if its version is still v
    return __atomic_compare_exchange_n(LINE_VER(ea), &v, v + 1, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}
static inline void line_take(u32 ea) { while (!line_try(ea, line_begin(ea))) line_wait(); }
static inline void line_done(u32 ea) { __atomic_fetch_add(LINE_VER(ea), 1, __ATOMIC_SEQ_CST); }
int  ppu_stwcx(PPUContext *c, u64 ea, u32 v);
int  ppu_stdcx(PPUContext *c, u64 ea, u64 v);
