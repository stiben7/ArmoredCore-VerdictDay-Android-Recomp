// RSX fragment program -> GLSL.
//
// A program is a sequence of 16-byte slots in guest memory. Each 32-bit word is stored with its two halfwords
// swapped relative to a big-endian read. An instruction that reads a constant (source type 2) is followed by one
// slot holding that vec4; the next instruction comes after it.
//   dst : [0] end, [1-6] dest reg, [7] fp16 dest, [8] set cc, [9-12] mask x,y,z,w, [13-16] input attribute,
//         [17-20] texture unit, [21] _bx2 on texture result, [22-23] precision, [24-29] opcode, [30] no dest,
//         [31] saturate
//   src0: [0-1] type (0 temp, 1 input, 2 constant), [2-7] reg, [8] fp16, [9-16] swizzle x,y,z,w, [17] negate,
//         [18] exec if <, [19] exec if ==, [20] exec if >, [21-28] cc swizzle x,y,z,w, [29] abs,
//         [30] cc register written by set-cc, [31] cc register tested
//   src1: same first 18 bits, [18] abs, [28-30] result scale, [31] opcode bit 6; else offset (IFE) [0-30];
//         LOOP/REP: [2-9] count, [10-17] init, [19-26] increment
//   src2: same first 18 bits, [18] abs, [19-29] address offset, [30] index by loop counter; end offset (IFE/LOOP)
// Inputs: 0 WPOS, 1 COL0, 2 COL1, 3 FOGC, 4..11 TEX0..7, 12 TEX8, 13 TEX9, 14 facing.
#include "rsx_shader.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

typedef struct { char *p; size_t n, cap; } Buf;
static void bp(Buf *b, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int k = vsnprintf(b->p + b->n, b->cap > b->n ? b->cap - b->n : 0, fmt, ap);
    va_end(ap);
    if (k > 0) b->n += (size_t)k;
    if (b->n >= b->cap) b->n = b->cap ? b->cap - 1 : 0;
}
#define BITS(v, lo, n) (((v) >> (lo)) & ((1u << (n)) - 1))
static const char SW[] = "xyzw";

static u32 fpw(u32 ea) { u32 v = rd32(ea); return (v << 16) | (v >> 16); }

enum { OP_NOP = 0, OP_KIL = 18, OP_TEX = 23, OP_TXP = 24, OP_TXD = 25, OP_TXL = 47, OP_TXB = 49, OP_BRK = 64, OP_CAL = 65,
       OP_IFE = 66, OP_LOOP = 67, OP_REP = 68, OP_RET = 69 };

static int src_is_const(u32 s) { return BITS(s, 0, 2) == 2; }
static u32 opcode_of(u32 dst, u32 s1) { return BITS(dst, 24, 6) | BITS(s1, 31, 1) << 6; }
static int is_flow_op(u32 op) { return op >= OP_BRK && op <= OP_RET; }

int rsx_fp_scan(u32 ea, FPInfo *info) {
    memset(info, 0, sizeof *info);
    u64 h = 1469598103934665603ull;
    for (u32 slot = 0; slot < 4096; slot++) {
        u32 a = ea + slot * 16;
        u32 dst = fpw(a), s0 = fpw(a + 4), s1 = fpw(a + 8), s2 = fpw(a + 12);
        u32 op = opcode_of(dst, s1);
        u32 w[4] = {dst, s0, s1, s2};
        for (int k = 0; k < 4; k++) { h ^= w[k]; h *= 1099511628211ull; }
        if (op == OP_TEX || op == OP_TXP || op == OP_TXD || op == OP_TXL || op == OP_TXB) info->tex_mask |= 1u << BITS(dst, 17, 4);
        int hasc = !is_flow_op(op) && (src_is_const(s0) || src_is_const(s1) || src_is_const(s2));
        if (hasc) {
            slot++;
            if (info->nconst < FP_MAX_CONST) info->const_off[info->nconst++] = slot * 16;
        }
        if (BITS(dst, 0, 1)) { info->size = (slot + 1) * 16; info->hash = h; return 0; }
    }
    return -1;
}

typedef struct {
    u32 dst, s0, s1, s2;
    int cidx;   // constant slot index (fc[cidx]) or -1
} FPI;

static void src_str(char *out, const FPI *i, int n, const char *inputs[16]) {
    u32 s = n == 0 ? i->s0 : n == 1 ? i->s1 : i->s2;
    char base[64];
    switch (BITS(s, 0, 2)) {
    case 0: snprintf(base, sizeof base, BITS(s, 8, 1) ? "h[%u]" : "r[%u]", BITS(s, 2, 6)); break;
    case 1: snprintf(base, sizeof base, "%s", inputs[BITS(i->dst, 13, 4)]); break;
    case 2: snprintf(base, sizeof base, "fc[%d]", i->cidx); break;
    default: snprintf(base, sizeof base, "vec4(0.0)"); break;
    }
    char sw[5] = {SW[BITS(s, 9, 2)], SW[BITS(s, 11, 2)], SW[BITS(s, 13, 2)], SW[BITS(s, 15, 2)], 0};
    char t[160];
    snprintf(t, sizeof t, strcmp(sw, "xyzw") ? "%s.%s" : "%s", base, sw);
    int ab = n == 0 ? BITS(i->s0, 29, 1) : n == 1 ? BITS(i->s1, 18, 1) : BITS(i->s2, 18, 1);
    if (ab) { char u[180]; snprintf(u, sizeof u, "abs(%s)", t); strcpy(t, u); }
    sprintf(out, BITS(s, 17, 1) ? "(-%s)" : "%s", t);
}

// exec condition for component c (cc swizzle) -> "true", "false" or an expression
static void cond_str(char *out, const FPI *i, int c) {
    u32 lt = BITS(i->s0, 18, 1), eq = BITS(i->s0, 19, 1), gt = BITS(i->s0, 20, 1);
    if (lt && eq && gt) { strcpy(out, "true"); return; }
    if (!lt && !eq && !gt) { strcpy(out, "false"); return; }
    static const char *op[8] = {"", ">", "==", ">=", "<", "!=", "<=", ""};   // index = gt | eq<<1 | lt<<2
    char v[24];
    sprintf(v, "cc[%u].%c", BITS(i->s0, 31, 1), SW[BITS(i->s0, 21 + 2 * c, 2)]);
    sprintf(out, "(%s %s 0.0)", v, op[gt | eq << 1 | lt << 2]);
}

static void any_cond(char *out, const FPI *i) {   // for KIL / IFE / loops: all components of the cc swizzle
    char c0[64];
    cond_str(c0, i, 0);
    if (!strcmp(c0, "true") || !strcmp(c0, "false")) { strcpy(out, c0); return; }
    char c1[64], c2[64], c3[64];
    cond_str(c1, i, 1); cond_str(c2, i, 2); cond_str(c3, i, 3);
    sprintf(out, "(%s || %s || %s || %s)", c0, c1, c2, c3);
}

static const char *tex_sampler(u64 dims, u32 unit) {
    if (dims >> (32 + unit) & 1) return "samplerCube";
    switch ((dims >> (2 * unit)) & 3) { case 3: return "sampler3D"; default: return "sampler2D"; }
}
static const char *tex_coord(u64 dims, u32 unit) {
    if (dims >> (32 + unit) & 1) return "xyz";
    return ((dims >> (2 * unit)) & 3) == 3 ? "xyz" : "xy";
}

int rsx_fp_translate(u32 ea, u32 ctrl, u64 tex_dims, char *out, size_t cap, FPInfo *info) {
    if (rsx_fp_scan(ea, info)) return -1;
    Buf b = {out, 0, cap};
    out[0] = 0;
    static const char *inputs[16] = {"wpos", "v1", "v2", "v5.xxxx", "v7", "v8", "v9", "v10", "v11", "v12", "v13", "v14",
                                     "v15", "v6", "facing", "vec4(0.0)"};
    for (int n = 1; n < 16; n++) bp(&b, "in vec4 v%d;\n", n);
    bp(&b, "layout(location = 0) out vec4 ocol0;\nlayout(location = 1) out vec4 ocol1;\n"
           "layout(location = 2) out vec4 ocol2;\nlayout(location = 3) out vec4 ocol3;\n");
    bp(&b, "uniform vec4 fc[%u];\nuniform vec4 tex_scale[16];\nuniform vec4 fp_alpha;   // x: func (0 = off), y: ref\n",
       info->nconst ? info->nconst : 1);
    for (u32 u = 0; u < 16; u++)
        if (info->tex_mask >> u & 1) bp(&b, "uniform %s tex%u;\n", tex_sampler(tex_dims, u), u);
    bp(&b, "//REGS\nvec4 wpos; vec4 facing;\n");
    bp(&b, "uint pk(vec4 v, float lo, float hi, float sc) { uvec4 u = uvec4(clamp(v, lo, hi) * sc + (lo < 0.0 ? 0.0 : 0.5));\n"
           "  return (u.x & 255u) | ((u.y & 255u) << 8) | ((u.z & 255u) << 16) | ((u.w & 255u) << 24); }\n"
           "vec4 upb(float f) { uint u = floatBitsToUint(f);\n"
           "  return vec4(float(u & 255u), float((u >> 8) & 255u), float((u >> 16) & 255u), float(u >> 24)) / 255.0; }\n"
           "vec4 up4(float f) { uint u = floatBitsToUint(f); ivec4 s = ivec4(int(u << 24) >> 24, int(u << 16) >> 24,\n"
           "  int(u << 8) >> 24, int(u) >> 24); return clamp(vec4(s) / 127.0, -1.0, 1.0); }\n"
           "float h2f(uint x) { uint s = (x >> 15) & 1u, e = (x >> 10) & 31u, m = x & 1023u; float v;\n"
           "  if (e == 0u) v = float(m) * exp2(-24.0); else if (e == 31u) v = 65504.0; else v = (1.0 + float(m) / 1024.0) * exp2(float(e) - 15.0);\n"
           "  return s == 1u ? -v : v; }\n"
           "uint f2h(float f) { uint u = floatBitsToUint(f); uint s = (u >> 16) & 0x8000u; int e = int((u >> 23) & 255u) - 112;\n"
           "  uint m = (u >> 13) & 1023u; if (e <= 0) return s; if (e >= 31) return s | 0x7bffu; return s | (uint(e) << 10) | m; }\n"
           "vec4 up2(float f) { uint u = floatBitsToUint(f); return vec4(h2f(u & 65535u), h2f(u >> 16), 0.0, 0.0); }\n"
           "float pk2(vec4 v) { return uintBitsToFloat(f2h(v.x) | (f2h(v.y) << 16)); }\n"
           "vec4 d2c(float d) { uint z = uint(d * 16777215.0 + 0.5);\n"
           "  return vec4(float((z >> 8) & 255u), float(z & 255u), 0.0, float(z >> 16)) / 255.0; }\n"
           "vec4 up16(float f) { uint u = floatBitsToUint(f); return vec4(float(u & 65535u), float(u >> 16), 0.0, 0.0) / 65535.0; }\n"
           "float pk16(vec4 v) { uvec2 q = uvec2(clamp(v.xy, 0.0, 1.0) * 65535.0 + 0.5); return uintBitsToFloat(q.x | (q.y << 16)); }\n");
    bp(&b, "void prog() {\n");

    // pass 1: decode slots into instructions; pass 2 emits with structured flow control
    FPI insn[1024];
    u32 slot_of[1024], n = 0, cidx = 0;
    for (u32 slot = 0; slot * 16 < info->size && n < 1024; slot++) {
        u32 a = ea + slot * 16;
        FPI *i = &insn[n];
        i->dst = fpw(a); i->s0 = fpw(a + 4); i->s1 = fpw(a + 8); i->s2 = fpw(a + 12);
        i->cidx = -1;
        slot_of[n] = slot;
        u32 op = opcode_of(i->dst, i->s1);
        if (!is_flow_op(op) && (src_is_const(i->s0) || src_is_const(i->s1) || src_is_const(i->s2))) { i->cidx = cidx++; slot++; }
        n++;
    }
    // open blocks: when slot cl_slot is reached, kind 0 prints "} else {" and becomes kind 1 closing at cl_end;
    // kind 1 closes an if, kind 2 closes a loop
    u32 cl_slot[64], cl_kind[64], cl_end[64], ncl = 0, loopdepth = 0, loopvar = 0;
    for (u32 k = 0; k < n; k++) {
        const FPI *i = &insn[k];
        u32 slot = slot_of[k];
        while (ncl && cl_slot[ncl - 1] <= slot) {
            ncl--;
            if (cl_kind[ncl] == 0) { bp(&b, "  } else {\n"); cl_slot[ncl] = cl_end[ncl]; cl_kind[ncl] = 1; ncl++;
                                     if (cl_slot[ncl - 1] > slot) break; continue; }
            if (cl_kind[ncl] == 2) loopdepth--;
            bp(&b, "  }\n");
        }
        u32 op = opcode_of(i->dst, i->s1);
        char s0[256], s1[256], s2[256], c[256];
        src_str(s0, i, 0, inputs); src_str(s1, i, 1, inputs); src_str(s2, i, 2, inputs);
        bp(&b, "  // slot %u: %08x %08x %08x %08x op %u\n", slot, i->dst, i->s0, i->s1, i->s2, op);
        if (op == OP_IFE) {
            u32 els = BITS(i->s1, 0, 31) >> 2, end = BITS(i->s2, 0, 31) >> 2;
            any_cond(c, i);
            if (end <= slot + 1 || ncl >= 63) continue;
            bp(&b, "  if (%s) {\n", c);
            if (els > slot + 1 && els < end) { cl_slot[ncl] = els; cl_kind[ncl] = 0; cl_end[ncl] = end; }
            else if (els == slot + 1 && els < end) { bp(&b, "  } else {\n"); cl_slot[ncl] = end; cl_kind[ncl] = 1; }
            else { cl_slot[ncl] = end; cl_kind[ncl] = 1; }
            ncl++;
            continue;
        }
        if (op == OP_LOOP || op == OP_REP) {
            u32 cnt = BITS(i->s1, 2, 8), init = BITS(i->s1, 10, 8), end = BITS(i->s2, 0, 31) >> 2;
            s32 inc = (s32)(BITS(i->s1, 19, 8) << 24) >> 24;
            if (end <= slot + 1 || ncl >= 63) continue;
            any_cond(c, i);
            bp(&b, "  if (%s) for (int i%u = 0, l%u = %u; i%u < %u; i%u++, l%u += %d) {\n", c, loopvar, loopvar, init, loopvar, cnt,
               loopvar, loopvar, inc);
            loopvar++; loopdepth++;
            cl_slot[ncl] = end; cl_kind[ncl] = 2; ncl++;
            continue;
        }
        if (op == OP_BRK) { any_cond(c, i); if (loopdepth) bp(&b, "  if (%s) break;\n", c); continue; }
        if (op == OP_RET) { any_cond(c, i); bp(&b, "  if (%s) return;\n", c); continue; }
        if (op == OP_CAL || op == OP_NOP || op == 61 || op == 62) continue;
        if (op == OP_KIL) { any_cond(c, i); bp(&b, "  if (%s) discard;\n", c); continue; }

        u32 unit = BITS(i->dst, 17, 4);
        const char *tc = tex_coord(tex_dims, unit);
        int zc = (int)(tex_dims >> (48 + unit)) & 1;   // a depth buffer read as A8R8G8B8
        char e[700];
        switch (op) {
        case 1: sprintf(e, "%s", s0); break;
        case 2: sprintf(e, "%s * %s", s0, s1); break;
        case 3: sprintf(e, "%s + %s", s0, s1); break;
        case 4: sprintf(e, "%s * %s + %s", s0, s1, s2); break;
        case 5: sprintf(e, "vec4(dot(%s.xyz, %s.xyz))", s0, s1); break;
        case 6: sprintf(e, "vec4(dot(%s, %s))", s0, s1); break;
        case 7: sprintf(e, "vec4(1.0, %s.y * %s.y, %s.z, %s.w)", s0, s1, s0, s1); break;
        case 8: sprintf(e, "min(%s, %s)", s0, s1); break;
        case 9: sprintf(e, "max(%s, %s)", s0, s1); break;
        case 10: sprintf(e, "vec4(lessThan(%s, %s))", s0, s1); break;
        case 11: sprintf(e, "vec4(greaterThanEqual(%s, %s))", s0, s1); break;
        case 12: sprintf(e, "vec4(lessThanEqual(%s, %s))", s0, s1); break;
        case 13: sprintf(e, "vec4(greaterThan(%s, %s))", s0, s1); break;
        case 14: sprintf(e, "vec4(notEqual(%s, %s))", s0, s1); break;
        case 15: sprintf(e, "vec4(equal(%s, %s))", s0, s1); break;
        case 16: sprintf(e, "fract(%s)", s0); break;
        case 17: sprintf(e, "floor(%s)", s0); break;
        case 19: sprintf(e, "vec4(uintBitsToFloat(pk(%s, -1.0, 1.0, 127.0)))", s0); break;   // PK4 (approximate)
        case 20: sprintf(e, "up4(%s.x)", s0); break;
        case 21: sprintf(e, "dFdx(%s)", s0); break;
        case 22: sprintf(e, "dFdy(%s)", s0); break;
        case OP_TEX: sprintf(e, "texture(tex%u, (%s * tex_scale[%u]).%s)", unit, s0, unit, tc); break;
        case OP_TXP: sprintf(e, "texture(tex%u, ((%s / %s.w) * tex_scale[%u]).%s)", unit, s0, s0, unit, tc); break;
        case OP_TXD: sprintf(e, "textureGrad(tex%u, (%s * tex_scale[%u]).%s, %s.%s, %s.%s)", unit, s0, unit, tc, s1, tc, s2, tc); break;
        case 26: sprintf(e, "vec4(1.0 / %s.x)", s0); break;
        case 27: sprintf(e, "vec4(inversesqrt(abs(%s.x)))", s0); break;
        case 28: sprintf(e, "vec4(exp2(%s.x))", s0); break;
        case 29: sprintf(e, "vec4(log2(%s.x))", s0); break;
        case 30: sprintf(e, "vec4(1.0, max(%s.x, 0.0), %s.x > 0.0 ? exp2(clamp(%s.w, -127.9961, 127.9961) * log2(max(%s.y, 1e-30))) : 0.0, 1.0)",
                         s0, s0, s0, s0); break;
        case 31: sprintf(e, "mix(%s, %s, %s)", s2, s1, s0); break;
        case 32: sprintf(e, "vec4(1.0)"); break;
        case 33: sprintf(e, "vec4(0.0)"); break;
        case 34: sprintf(e, "vec4(cos(%s.x))", s0); break;
        case 35: sprintf(e, "vec4(sin(%s.x))", s0); break;
        case 36: sprintf(e, "vec4(pk2(%s))", s0); break;
        case 37: sprintf(e, "up2(%s.x)", s0); break;
        case 38: sprintf(e, "vec4(pow(%s.x, %s.x))", s0, s1); break;
        case 39: sprintf(e, "vec4(uintBitsToFloat(pk(%s, 0.0, 1.0, 255.0)))", s0); break;
        case 40: sprintf(e, "upb(%s.x)", s0); break;
        case 41: sprintf(e, "vec4(pk16(%s))", s0); break;
        case 42: sprintf(e, "up16(%s.x)", s0); break;
        case 44: sprintf(e, "vec4(uintBitsToFloat(pk(pow(clamp(%s, 0.0, 1.0), vec4(1.0 / 2.2)), 0.0, 1.0, 255.0)))", s0); break;
        case 45: sprintf(e, "pow(upb(%s.x), vec4(2.2))", s0); break;
        case 46: sprintf(e, "vec4(dot(%s.xy, %s.xy) + %s.x)", s0, s1, s2); break;
        case OP_TXL: sprintf(e, "textureLod(tex%u, (%s * tex_scale[%u]).%s, %s.x)", unit, s0, unit, tc, s1); break;
        case OP_TXB: sprintf(e, "texture(tex%u, (%s * tex_scale[%u]).%s, %s.x)", unit, s0, unit, tc, s1); break;
        case 54: sprintf(e, "(%s - 2.0 * dot(%s.xyz, %s.xyz) * %s)", s1, s0, s1, s0); break;
        case 56: sprintf(e, "vec4(dot(%s.xy, %s.xy))", s0, s1); break;
        case 57: sprintf(e, "vec4(normalize(%s.xyz), 1.0)", s0); break;
        case 58: sprintf(e, "(%s / %s.x)", s0, s1); break;
        case 59: sprintf(e, "(%s * inversesqrt(%s.x))", s0, s1); break;
        case 60: sprintf(e, "vec4(1.0, %s.y, %s.y > 0.0 ? exp2(%s.w) : 0.0, 1.0)", s0, s0, s0); break;
        default: sprintf(e, "vec4(0.0) /* op %u */", op); break;
        }
        if (zc && (op == OP_TEX || op == OP_TXP || op == OP_TXD || op == OP_TXL || op == OP_TXB)) {
            char z[700];
            snprintf(z, sizeof z, "d2c(%.600s.x)", e);
            strcpy(e, z);
        }
        // result modifiers: texture _bx2, scale, precision clamp, saturate
        char v[900];
        if ((op == OP_TEX || op == OP_TXP || op == OP_TXD || op == OP_TXL || op == OP_TXB) && BITS(i->dst, 21, 1))
            snprintf(v, sizeof v, "(%s * 2.0 - 1.0)", e);
        else snprintf(v, sizeof v, "(%s)", e);
        static const char *scale[8] = {"", " * 2.0", " * 4.0", " * 8.0", "", " * 0.5", " * 0.25", " * 0.125"};
        u32 sc = BITS(i->s1, 28, 3);
        bp(&b, "  {\n  vec4 t = %s%s;\n", v, scale[sc]);
        u32 prec = BITS(i->dst, 22, 2);
        if (prec == 2) bp(&b, "  t = clamp(t, -2.0, 2.0);\n");
        else if (prec == 3) bp(&b, "  t = clamp(t, -1.0, 1.0);\n");
        if (BITS(i->dst, 31, 1)) bp(&b, "  t = clamp(t, 0.0, 1.0);\n");
        u32 reg = BITS(i->dst, 1, 6);
        char d[16];
        sprintf(d, BITS(i->dst, 7, 1) ? "h[%u]" : "r[%u]", reg);
        for (int cpt = 0; cpt < 4; cpt++) {
            if (!BITS(i->dst, 9 + cpt, 1)) continue;
            char ct[64];
            cond_str(ct, i, cpt);
            if (!strcmp(ct, "false")) continue;
            const char *pre = strcmp(ct, "true") ? "if " : "";   // ct is parenthesised when not "true"
            const char *cnd = strcmp(ct, "true") ? ct : "";
            if (!BITS(i->dst, 30, 1)) bp(&b, "  %s%s %s.%c = t.%c;\n", pre, cnd, d, SW[cpt], SW[cpt]);
            if (BITS(i->dst, 8, 1)) bp(&b, "  %s%s cc[%u].%c = t.%c;\n", pre, cnd, BITS(i->s0, 30, 1), SW[cpt], SW[cpt]);
        }
        bp(&b, "  }\n");
    }
    while (ncl--) bp(&b, "  }\n");
    bp(&b, "}\n");

    // main: inputs, run, outputs (32-bit exports from R0/R2/R3/R4, else H0/H4/H6/H8), depth from R1.z / H2.z
    int r32 = (ctrl & 0x40) != 0;
    bp(&b, "void main() {\n"
           "  wpos = gl_FragCoord;\n  facing = vec4(gl_FrontFacing ? 1.0 : -1.0);\n"
           "  prog();\n");
    if (r32) bp(&b, "  ocol0 = r[0]; ocol1 = r[2]; ocol2 = r[3]; ocol3 = r[4];\n");
    else bp(&b, "  ocol0 = h[0]; ocol1 = h[4]; ocol2 = h[6]; ocol3 = h[8];\n");
    if (ctrl & 0xE) bp(&b, "  gl_FragDepth = %s;\n", r32 ? "r[1].z" : "h[2].z");
    // alpha test (RSX does it after the program): func is a GL compare enum - 0x200 (0 never .. 7 always)
    bp(&b, "  if (fp_alpha.x > 0.5) { float a = ocol0.a; int f = int(fp_alpha.x) - 1; float rf = fp_alpha.y; bool pass =\n"
           "    f == 0 ? false : f == 1 ? a < rf : f == 2 ? a == rf : f == 3 ? a <= rf : f == 4 ? a > rf : f == 5 ? a != rf :\n"
           "    f == 6 ? a >= rf : true; if (!pass) discard; }\n");
    bp(&b, "}\n");
    return b.n + 1 >= cap ? -1 : 0;
}

// Registers as single variables instead of arrays: r[4] -> r4, with a declaration of the used ones at the line "//REGS".
// Mobile compilers (Adreno) keep arrays in slow memory: one frame of the World Menu took 900 ms on the GPU.
int rsx_split_regs(char *src, size_t cap) {
    static const char *nm[5] = {"r", "h", "cc", "o", "a"};
    static const char *type[5] = {"vec4", "vec4", "vec4", "vec4", "ivec4"};
    static const char *init[5] = {"vec4(0.0)", "vec4(0.0)", "vec4(0.0)", "vec4(0.0, 0.0, 0.0, 1.0)", "ivec4(0)"};
    unsigned char used[5][128] = {{0}};
    char *in = src, *out = src, prev = ' ';
    while (*in) {
        int k = -1;
        if (!((prev >= 'a' && prev <= 'z') || (prev >= 'A' && prev <= 'Z') || (prev >= '0' && prev <= '9') || prev == '_'))
            for (k = 4; k >= 0; k--) {
                size_t l = strlen(nm[k]);
                if (!strncmp(in, nm[k], l) && in[l] == '[' && in[l + 1] >= '0' && in[l + 1] <= '9') break;
            }
        if (k < 0) { prev = *out++ = *in++; continue; }
        in += strlen(nm[k]) + 1;
        unsigned n = 0;
        while (*in >= '0' && *in <= '9') n = n * 10 + (*in++ - '0');
        if (*in != ']' || n > 127) return -1;
        in++;
        used[k][n] = 1;
        out += sprintf(out, "%s%u", nm[k], n);   // always shorter than what was read
        prev = '0';
    }
    *out = 0;
    char d[8192], *at = strstr(src, "//REGS\n");
    size_t n = 0;
    if (!at) return -1;
    for (int k = 0; k < 5; k++)
        for (int i = 0; i < 128; i++)
            if (used[k][i]) n += snprintf(d + n, sizeof d - n, "%s %s%d = %s;\n", type[k], nm[k], i, init[k]);
    if (strlen(src) + n + 1 > cap) return -1;
    memmove(at + n, at + 7, strlen(at + 7) + 1);
    memcpy(at, d, n);
    return 0;
}
