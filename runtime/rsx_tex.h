// Texture formats and vertex attributes of the RSX, decoded on the CPU (included by the renderer only).
#pragma once
#include "rsx.h"
#include <string.h>

static u32 tex_bpp(u32 f) {
    switch (f) {
    case 0x81: return 1;
    case 0x82: case 0x83: case 0x84: case 0x8B: case 0x8F: case 0x92: case 0x93: case 0x94: case 0x97: case 0x98:
    case 0x99: case 0x9D: case 0xAD: case 0xAE: return 2;
    case 0x9A: return 8;
    case 0x9B: return 16;
    default: return 4;
    }
}

static u32 morton(u32 x, u32 y, u32 lw, u32 lh) {
    u32 off = 0, sh = 0;
    for (u32 b = 0; lw > b || lh > b; b++) {
        if (lw > b) off |= ((x >> b) & 1) << sh++;
        if (lh > b) off |= ((y >> b) & 1) << sh++;
    }
    return off;
}
static u32 ilog2(u32 v) { u32 r = 0; while ((1u << r) < v) r++; return r; }

static u8 u5(u32 v) { return (u8)((v << 3) | (v >> 2)); }
static u8 u6(u32 v) { return (u8)((v << 2) | (v >> 4)); }
static u8 u4(u32 v) { return (u8)(v * 17); }
static float h2f(u16 h) {
    u32 s = (h >> 15) & 1, e = (h >> 10) & 31, m = h & 1023;
    u32 bits;
    if (!e) { if (!m) bits = s << 31; else { float f = m / 16777216.0f; return s ? -f : f; } }
    else if (e == 31) bits = (s << 31) | 0x7F800000 | (m << 13);
    else bits = (s << 31) | ((e + 112) << 23) | (m << 13);
    float f;
    memcpy(&f, &bits, 4);
    return f;
}
static u8 f2u8(float f) { return f <= 0 ? 0 : f >= 1 ? 255 : (u8)(f * 255.0f + 0.5f); }

// one texel at guest address p -> A,R,G,B
static void texel(u32 f, u32 p, u8 o[4]) {
    switch (f) {
    case 0x81: o[0] = o[1] = o[2] = o[3] = rd8(p); break;
    case 0x82: { u32 v = rd16(p); o[0] = v >> 15 ? 255 : 0; o[1] = u5((v >> 10) & 31); o[2] = u5((v >> 5) & 31); o[3] = u5(v & 31); } break;
    case 0x83: { u32 v = rd16(p); o[0] = u4(v >> 12); o[1] = u4((v >> 8) & 15); o[2] = u4((v >> 4) & 15); o[3] = u4(v & 15); } break;
    case 0x84: { u32 v = rd16(p); o[0] = 255; o[1] = u5(v >> 11); o[2] = u6((v >> 5) & 63); o[3] = u5(v & 31); } break;
    case 0x97: { u32 v = rd16(p); o[1] = u5(v >> 11); o[2] = u5((v >> 6) & 31); o[3] = u5((v >> 1) & 31); o[0] = v & 1 ? 255 : 0; } break;
    case 0x9D: { u32 v = rd16(p); o[0] = 255; o[1] = u5((v >> 10) & 31); o[2] = u5((v >> 5) & 31); o[3] = u5(v & 31); } break;
    case 0x8B: case 0x98: { u32 v = rd16(p); o[0] = o[2] = (u8)(v >> 8); o[1] = o[3] = (u8)v; } break;
    case 0x94: case 0x92: { u32 v = rd16(p); o[0] = o[1] = o[2] = o[3] = (u8)(v >> 8); } break;
    case 0x95: { u32 v = rd32(p); o[0] = o[2] = (u8)(v >> 24); o[1] = o[3] = (u8)(v >> 8); } break;
    case 0x9A: { o[1] = f2u8(h2f(rd16(p))); o[2] = f2u8(h2f(rd16(p + 2))); o[3] = f2u8(h2f(rd16(p + 4))); o[0] = f2u8(h2f(rd16(p + 6))); } break;
    case 0x9B: { float c[4]; for (int k = 0; k < 4; k++) { u32 v = rd32(p + 4 * k); memcpy(&c[k], &v, 4); }
                 o[1] = f2u8(c[0]); o[2] = f2u8(c[1]); o[3] = f2u8(c[2]); o[0] = f2u8(c[3]); } break;
    case 0x9C: { u32 v = rd32(p); float c; memcpy(&c, &v, 4); o[0] = o[1] = o[2] = o[3] = f2u8(c); } break;
    case 0x9F: { o[0] = o[2] = f2u8(h2f(rd16(p))); o[1] = o[3] = f2u8(h2f(rd16(p + 2))); } break;
    case 0x90: case 0x91: { u32 v = rd32(p); o[0] = o[1] = o[2] = o[3] = (u8)(v >> 24); } break;
    case 0x9E: { u32 v = rd32(p); o[0] = 255; o[1] = (u8)(v >> 16); o[2] = (u8)(v >> 8); o[3] = (u8)v; } break;
    default: { u32 v = rd32(p); o[0] = (u8)(v >> 24); o[1] = (u8)(v >> 16); o[2] = (u8)(v >> 8); o[3] = (u8)v; } break;   // A8R8G8B8
    }
}

static void dxt_color(u32 c0, u32 c1, int mode4, u8 pal[4][4]) {   // pal[i] = R,G,B,A
    pal[0][0] = u5(c0 >> 11); pal[0][1] = u6((c0 >> 5) & 63); pal[0][2] = u5(c0 & 31); pal[0][3] = 255;
    pal[1][0] = u5(c1 >> 11); pal[1][1] = u6((c1 >> 5) & 63); pal[1][2] = u5(c1 & 31); pal[1][3] = 255;
    for (int k = 0; k < 3; k++) {
        if (mode4 || c0 > c1) { pal[2][k] = (u8)((2 * pal[0][k] + pal[1][k]) / 3); pal[3][k] = (u8)((pal[0][k] + 2 * pal[1][k]) / 3); }
        else { pal[2][k] = (u8)((pal[0][k] + pal[1][k]) / 2); pal[3][k] = 0; }
    }
    pal[2][3] = 255;
    pal[3][3] = (mode4 || c0 > c1) ? 255 : 0;
}

static void decode_dxt(u32 f, u32 ea, u32 w, u32 h, u32 pitch, u8 *out /* RGBA */) {
    u32 bs = f == 0x86 ? 8 : 16, bw = (w + 3) / 4, bh = (h + 3) / 4;
    for (u32 by = 0; by < bh; by++)
        for (u32 bx = 0; bx < bw; bx++) {
            const u8 *b = G + ea + by * pitch + bx * bs;
            const u8 *cb = bs == 16 ? b + 8 : b;
            u32 c0 = cb[0] | cb[1] << 8, c1 = cb[2] | cb[3] << 8, idx = cb[4] | cb[5] << 8 | cb[6] << 16 | (u32)cb[7] << 24;
            u8 pal[4][4];
            dxt_color(c0, c1, f != 0x86, pal);
            u8 al[8];
            if (f == 0x88) {
                al[0] = b[0]; al[1] = b[1];
                for (int k = 2; k < 8; k++)
                    al[k] = al[0] > al[1] ? (u8)(((8 - k) * al[0] + (k - 1) * al[1]) / 7)
                                          : k < 6 ? (u8)(((6 - k) * al[0] + (k - 1) * al[1]) / 5) : k == 6 ? 0 : 255;
            }
            u64 abits = 0;
            if (f == 0x88) for (int k = 0; k < 6; k++) abits |= (u64)b[2 + k] << (8 * k);
            for (u32 py = 0; py < 4; py++)
                for (u32 px = 0; px < 4; px++) {
                    u32 x = bx * 4 + px, y = by * 4 + py;
                    if (x >= w || y >= h) continue;
                    u32 i = py * 4 + px;
                    u8 *o = out + (y * w + x) * 4;
                    memcpy(o, pal[(idx >> (2 * i)) & 3], 4);
                    if (f == 0x87) o[3] = u4((b[i / 2] >> (4 * (i & 1))) & 15);
                    else if (f == 0x88) o[3] = al[(abits >> (3 * i)) & 7];
                }
        }
}

// one image (a mip level of a face) in guest memory: pitch between rows (of blocks for DXT), total size
static u32 img_pitch(u32 f, int ln, u32 w, u32 pitch) {
    if (ln && pitch) return pitch;
    return f >= 0x86 && f <= 0x88 ? (w + 3) / 4 * (f == 0x86 ? 8 : 16) : w * tex_bpp(f);
}
static u32 img_rows(u32 f, u32 h) { return f >= 0x86 && f <= 0x88 ? (h + 3) / 4 : h; }

static void fetch(u32 type, u32 size, u32 p, float o[4]) {
    o[0] = o[1] = o[2] = 0; o[3] = 1;
    switch (type) {
    case 1: for (u32 k = 0; k < size; k++) { s16 v = (s16)rd16(p + 2 * k); o[k] = v < 0 ? v / 32768.0f : v / 32767.0f; } break;
    case 2: for (u32 k = 0; k < size; k++) { u32 v = rd32(p + 4 * k); memcpy(&o[k], &v, 4); } break;
    case 3: for (u32 k = 0; k < size; k++) o[k] = h2f(rd16(p + 2 * k)); break;
    case 4: for (u32 k = 0; k < size; k++) o[k] = rd8(p + k) / 255.0f; break;
    case 5: for (u32 k = 0; k < size; k++) o[k] = (s16)rd16(p + 2 * k); break;
    case 6: {   // CMP: x 11 bits, y 11 bits, z 10 bits (signed normalized)
        u32 v = rd32(p);
        s32 x = (s32)(v << 21) >> 21, y = (s32)((v >> 11) << 21) >> 21, z = (s32)v >> 22;
        o[0] = x / 1023.0f; o[1] = y / 1023.0f; o[2] = z / 511.0f;
    } break;
    case 7: for (u32 k = 0; k < size; k++) o[k] = rd8(p + k); break;
    default: break;
    }
}
