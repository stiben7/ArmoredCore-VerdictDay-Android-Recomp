// RSX vertex program -> GLSL (330 core / 300 es body).
//
// Instruction = 4 words d0..d3 (as uploaded through TRANSFORM_PROGRAM). Each instruction carries one vector op and
// one scalar op that execute together (both read their sources before either writes). Field layout:
//   d0: [0-1] addr swizzle, [2-9] condition swizzle w,z,y,x, [10-12] cond, [13] cond test, [14] cc update 0,
//       [15-20] vector temp dest, [21-23] src0/1/2 abs, [24] address reg a1, [25] cc reg 1, [26] saturate,
//       [27] indexed input, [29] cc update 1, [30] vector result goes to the output register; [23] also iaddrh2
//   d1: [0-7] src0 high, [8-11] input index, [12-21] constant index, [22-26] vector op, [27-31] scalar op
//   d2: [0-5] src2 high, [6-22] src1, [23-31] src0 low; [0-5] iaddrh; [8-9] vertex texture unit
//   d3: [0] end, [1] indexed constant, [2-6] output dest, [7-12] scalar temp dest, [13-16] vector mask w,z,y,x,
//       [17-20] scalar mask w,z,y,x, [21-31] src2 low; [29-31] iaddrl, [23-27] branch bit index, [28] branch-if-true
//   source (17 bits): [0-1] type (1 temp, 2 input, 3 constant), [2-7] temp index, [8-15] swizzle w,z,y,x, [16] negate
// Outputs o[0..15]: 0 position, 1 col0, 2 col1, 3 bfc0, 4 bfc1, 5 fog/clip0-2, 6 point size/clip3-5/tc9,
// 7..14 tc0..tc7, 15 tc8.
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

typedef struct { u32 d0, d1, d2, d3; } VPI;

// scalar flow-control ops (BRA, BRI, CAL, CLI, RET, BRB, CLB)
static int is_flow(u32 sop) { return sop == 8 || sop == 9 || sop == 0xa || sop == 0xb || sop == 0xc || sop == 0x11 || sop == 0x12; }

static void src_str(char *out, const VPI *i, int n) {
    u32 s;
    if (n == 0) s = BITS(i->d2, 23, 9) | (BITS(i->d1, 0, 8) << 9);
    else if (n == 1) s = BITS(i->d2, 6, 17);
    else s = BITS(i->d3, 21, 11) | (BITS(i->d2, 0, 6) << 11);
    u32 type = BITS(s, 0, 2);
    char base[64];
    switch (type) {
    case 1: snprintf(base, sizeof base, "r[%u]", BITS(s, 2, 6)); break;
    case 2: snprintf(base, sizeof base, "in%u", BITS(i->d1, 8, 4)); break;
    case 3:
        if (BITS(i->d3, 1, 1)) {
            char sw = SW[BITS(i->d0, 0, 2)];
            snprintf(base, sizeof base, "vci(a[%u].%c + %u)", BITS(i->d0, 24, 1), sw, BITS(i->d1, 12, 10));
        } else {
            u32 c = BITS(i->d1, 12, 10);
            if (c < 468) snprintf(base, sizeof base, "vc[%u]", c);
            else snprintf(base, sizeof base, "vec4(0.0)");
        }
        break;
    default: snprintf(base, sizeof base, "vec4(0.0)"); break;
    }
    char sw[5] = {SW[BITS(s, 14, 2)], SW[BITS(s, 12, 2)], SW[BITS(s, 10, 2)], SW[BITS(s, 8, 2)], 0};
    int ab = n == 0 ? BITS(i->d0, 21, 1) : n == 1 ? BITS(i->d0, 22, 1) : BITS(i->d0, 23, 1);
    if (n == 2 && is_flow(BITS(i->d1, 27, 5))) ab = 0;   // bit 23 of d0 is iaddrh2 there
    char t[128];
    snprintf(t, sizeof t, strcmp(sw, "xyzw") ? "%s.%s" : "%s", base, sw);
    if (ab) { char u[140]; snprintf(u, sizeof u, "abs(%s)", t); strcpy(t, u); }
    sprintf(out, BITS(s, 16, 1) ? "(-%s)" : "%s", t);
}

static void cond_test(char *out, const VPI *i, char comp_swz) {
    static const char *op[8] = {"false", "<", "==", "<=", ">", "!=", ">=", "true"};
    u32 c = BITS(i->d0, 10, 3);
    if (!BITS(i->d0, 13, 1) || c == 7) { strcpy(out, "true"); return; }
    if (c == 0) { strcpy(out, "false"); return; }
    sprintf(out, "(cc[%u].%c %s 0.0)", BITS(i->d0, 25, 1), comp_swz, op[c]);
}

// write `val` (a vec4 expression in a temp) to dest with mask, saturate and the condition
static void emit_write(Buf *b, const VPI *i, const char *dest, const char *val, u32 mask /* bit0 x .. bit3 w */) {
    for (int c = 0; c < 4; c++) {
        if (!(mask >> c & 1)) continue;
        char sw = SW[BITS(i->d0, 8 - 2 * c, 2)];   // condition swizzle x at bits 8-9, y 6-7, z 4-5, w 2-3
        char ct[64];
        cond_test(ct, i, sw);
        const char *sat = BITS(i->d0, 26, 1) ? "clamp(" : "";
        const char *sat2 = BITS(i->d0, 26, 1) ? ", 0.0, 1.0)" : "";
        if (strcmp(ct, "true") == 0) bp(b, "  %s.%c = %s%s.%c%s;\n", dest, SW[c], sat, val, SW[c], sat2);
        else if (strcmp(ct, "false") != 0) bp(b, "  if (%s) %s.%c = %s%s.%c%s;\n", ct, dest, SW[c], sat, val, SW[c], sat2);
    }
}

static u32 vec_mask(const VPI *i) { return BITS(i->d3, 16, 1) | BITS(i->d3, 15, 1) << 1 | BITS(i->d3, 14, 1) << 2 | BITS(i->d3, 13, 1) << 3; }
static u32 sca_mask(const VPI *i) { return BITS(i->d3, 20, 1) | BITS(i->d3, 19, 1) << 1 | BITS(i->d3, 18, 1) << 2 | BITS(i->d3, 17, 1) << 3; }
static u32 br_addr(const VPI *i) { return BITS(i->d0, 23, 1) << 9 | BITS(i->d2, 0, 6) << 3 | BITS(i->d3, 29, 3); }


static void emit_insn(Buf *b, const VPI *i, u32 pc, int flow) {
    u32 vop = BITS(i->d1, 22, 5), sop = BITS(i->d1, 27, 5);
    char s0[200], s1[200], s2[200];
    src_str(s0, i, 0); src_str(s1, i, 1); src_str(s2, i, 2);
    char vexpr[600] = "", sexpr[300] = "";
    switch (vop) {
    case 0: break;
    case 1: sprintf(vexpr, "%s", s0); break;
    case 2: sprintf(vexpr, "%s * %s", s0, s1); break;
    case 3: sprintf(vexpr, "%s + %s", s0, s2); break;
    case 4: sprintf(vexpr, "%s * %s + %s", s0, s1, s2); break;
    case 5: sprintf(vexpr, "vec4(dot(%s.xyz, %s.xyz))", s0, s1); break;
    case 6: sprintf(vexpr, "vec4(dot(vec4(%s.xyz, 1.0), %s))", s0, s1); break;
    case 7: sprintf(vexpr, "vec4(dot(%s, %s))", s0, s1); break;
    case 8: sprintf(vexpr, "vec4(1.0, %s.y * %s.y, %s.z, %s.w)", s0, s1, s0, s1); break;
    case 9: sprintf(vexpr, "min(%s, %s)", s0, s1); break;
    case 0xa: sprintf(vexpr, "max(%s, %s)", s0, s1); break;
    case 0xb: sprintf(vexpr, "vec4(lessThan(%s, %s))", s0, s1); break;
    case 0xc: sprintf(vexpr, "vec4(greaterThanEqual(%s, %s))", s0, s1); break;
    case 0xd: sprintf(vexpr, "%s", s0); break;   // ARL: handled below
    case 0xe: sprintf(vexpr, "fract(%s)", s0); break;
    case 0xf: sprintf(vexpr, "floor(%s)", s0); break;
    case 0x10: sprintf(vexpr, "vec4(equal(%s, %s))", s0, s1); break;
    case 0x11: sprintf(vexpr, "vec4(0.0)"); break;
    case 0x12: sprintf(vexpr, "vec4(greaterThan(%s, %s))", s0, s1); break;
    case 0x13: sprintf(vexpr, "vec4(lessThanEqual(%s, %s))", s0, s1); break;
    case 0x14: sprintf(vexpr, "vec4(notEqual(%s, %s))", s0, s1); break;
    case 0x15: sprintf(vexpr, "vec4(1.0)"); break;
    case 0x16: sprintf(vexpr, "sign(%s)", s0); break;
    case 0x19: sprintf(vexpr, "vec4(0.0)"); break;   // TXL (vertex texture fetch): not supported yet
    default: sprintf(vexpr, "vec4(0.0) /* vop %u */", vop); break;
    }
    if (!is_flow(sop)) switch (sop) {
    case 0: break;
    case 1: sprintf(sexpr, "vec4(%s.x)", s2); break;
    case 2: sprintf(sexpr, "vec4(1.0 / %s.x)", s2); break;
    case 3: sprintf(sexpr, "vec4(rcc(%s.x))", s2); break;
    case 4: sprintf(sexpr, "vec4(inversesqrt(abs(%s.x)))", s2); break;
    case 5: sprintf(sexpr, "vexp(%s.x)", s2); break;
    case 6: sprintf(sexpr, "vlog(%s.x)", s2); break;
    case 7: sprintf(sexpr, "vlit(%s)", s2); break;
    case 0xd: sprintf(sexpr, "vec4(log2(%s.x))", s2); break;
    case 0xe: sprintf(sexpr, "vec4(exp2(%s.x))", s2); break;
    case 0xf: sprintf(sexpr, "vec4(sin(%s.x))", s2); break;
    case 0x10: sprintf(sexpr, "vec4(cos(%s.x))", s2); break;
    default: sprintf(sexpr, "vec4(0.0) /* sop %u */", sop); break;
    }
    bp(b, "  // %03u: %08x %08x %08x %08x  vop %u sop %u\n", pc, i->d0, i->d1, i->d2, i->d3, vop, sop);
    bp(b, "  {\n");
    if (vexpr[0]) bp(b, "  vec4 tv = %s;\n", vexpr);
    if (sexpr[0]) bp(b, "  vec4 ts = %s;\n", sexpr);
    u32 out = BITS(i->d3, 2, 5), vtmp = BITS(i->d0, 15, 6), stmp = BITS(i->d3, 7, 6), vres = BITS(i->d0, 30, 1);
    int ccu = BITS(i->d0, 14, 1) || BITS(i->d0, 29, 1);
    u32 ccsel = BITS(i->d0, 25, 1);
    // vector result: output register (if vec_result), temp, and/or condition register
    if (vexpr[0]) {
        u32 m = vec_mask(i);
        char d[32];
        if (vop == 0xd) {   // ARL -> address register a[vtmp & 1]
            for (int c = 0; c < 4; c++)
                if (m >> c & 1) bp(b, "  a[%u].%c = int(floor(tv.%c));\n", vtmp & 1, SW[c], SW[c]);
        } else {
            if (vres && out != 0x1f) { sprintf(d, "o[%u]", out & 15); emit_write(b, i, d, "tv", m); }
            if (vtmp != 0x3f) { sprintf(d, "r[%u]", vtmp); emit_write(b, i, d, "tv", m); }
            if (ccu) { sprintf(d, "cc[%u]", ccsel); emit_write(b, i, d, "tv", m); }
        }
    }
    // scalar result: output register (if !vec_result), temp, condition register (when the vector op has none)
    if (sexpr[0]) {
        u32 m = sca_mask(i);
        char d[32];
        if (!vres && out != 0x1f) { sprintf(d, "o[%u]", out & 15); emit_write(b, i, d, "ts", m); }
        if (stmp != 0x3f) { sprintf(d, "r[%u]", stmp); emit_write(b, i, d, "ts", m); }
        if (ccu && !vexpr[0]) { sprintf(d, "cc[%u]", ccsel); emit_write(b, i, d, "ts", m); }
    }
    if (flow && is_flow(sop)) {
        char ct[64];
        cond_test(ct, i, SW[BITS(i->d0, 8, 2)]);
        u32 tgt = br_addr(i);
        u32 bit = BITS(i->d3, 23, 5), want = BITS(i->d3, 28, 1);
        char cb[96];
        sprintf(cb, "(((branch_bits >> %u) & 1u) == %uu)", bit, want);
        switch (sop) {
        case 8: case 9: bp(b, "  if (%s) { pc = %u; continue; }\n", ct, tgt); break;
        case 0x11: bp(b, "  if (%s) { pc = %u; continue; }\n", cb, tgt); break;
        case 0xa: case 0xb: bp(b, "  if (%s) { stk[sp++ & 7] = %u; pc = %u; continue; }\n", ct, pc + 1, tgt); break;
        case 0x12: bp(b, "  if (%s) { stk[sp++ & 7] = %u; pc = %u; continue; }\n", cb, pc + 1, tgt); break;
        case 0xc: bp(b, "  if (%s) { if (sp == 0) { pc = -1; continue; } pc = stk[--sp & 7]; continue; }\n", ct); break;
        }
    }
    bp(b, "  }\n");
}

int rsx_vp_translate(const u32 *ucode, u32 start, char *out, size_t cap, u32 *in_mask, u32 *ninsn) {
    Buf b = {out, 0, cap};
    out[0] = 0;
    // find the instructions reachable from start: until an end bit, following branch targets
    u8 seen[512] = {0};
    u32 stack[64], sp = 0, maxpc = start, flow = 0, inputs = 0;
    stack[sp++] = start;
    while (sp) {
        u32 pc = stack[--sp];
        while (pc < 512 && !seen[pc]) {
            seen[pc] = 1;
            const VPI *i = (const VPI *)(ucode + pc * 4);
            u32 sop = BITS(i->d1, 27, 5);
            if (pc > maxpc) maxpc = pc;
            for (int n = 0; n < 3; n++) {
                u32 s = n == 0 ? (BITS(i->d2, 23, 9) | (BITS(i->d1, 0, 8) << 9)) : n == 1 ? BITS(i->d2, 6, 17)
                                                                                     : (BITS(i->d3, 21, 11) | (BITS(i->d2, 0, 6) << 11));
                if (BITS(s, 0, 2) == 2) inputs |= 1u << BITS(i->d1, 8, 4);
            }
            if (is_flow(sop)) {
                flow = 1;
                if (sop != 0xc && sp < 64) stack[sp++] = br_addr(i);
            }
            if (BITS(i->d3, 0, 1)) break;
            pc++;
        }
    }
    *in_mask = inputs;
    *ninsn = maxpc - start + 1;

    for (int n = 0; n < 16; n++)
        if (inputs >> n & 1) bp(&b, "layout(location = %d) in vec4 in%d;\n", n, n);
    bp(&b, "layout(std140) uniform VPConst { vec4 vc[468]; };\n"
           "vec4 vci(int i) { i &= 511; return i < 468 ? vc[i] : vec4(0.0); }\nuniform vec4 vp_scale;\nuniform vec4 vp_offset;\nuniform vec4 vp_window;\n"
           "uniform uint branch_bits;\n");
    for (int n = 1; n < 16; n++) bp(&b, "out vec4 v%d;\n", n);
    bp(&b, "float rcc(float x) { float r = 1.0 / x; float s = sign(r); r = abs(r);\n"
           "  return s * clamp(r, 5.42101e-20, 1.884467e19); }\n"
           "vec4 vexp(float x) { float f = floor(x); return vec4(exp2(f), x - f, exp2(x), 1.0); }\n"
           "vec4 vlog(float x) { float a = abs(x); float e = floor(log2(a));\n"
           "  return vec4(e, a / exp2(e), log2(a), 1.0); }\n"
           "vec4 vlit(vec4 s) { float d = max(s.x, 0.0); float sp = max(s.y, 0.0); float p = clamp(s.w, -127.9961, 127.9961);\n"
           "  return vec4(1.0, d, d > 0.0 ? exp2(p * log2(max(sp, 1e-30))) : 0.0, 1.0); }\n");
    bp(&b, "void main() {\n  vec4 r[64]; for (int k = 0; k < 64; k++) r[k] = vec4(0.0);\n"
           "  vec4 o[16]; for (int k = 0; k < 16; k++) o[k] = vec4(0.0, 0.0, 0.0, 1.0);\n"
           "  ivec4 a[2]; a[0] = ivec4(0); a[1] = ivec4(0);\n  vec4 cc[2]; cc[0] = vec4(0.0); cc[1] = vec4(0.0);\n");
    if (!flow) {
        for (u32 pc = start; pc <= maxpc; pc++) {
            if (!seen[pc]) continue;
            emit_insn(&b, (const VPI *)(ucode + pc * 4), pc, 0);
        }
    } else {
        bp(&b, "  int pc = %u; int stk[8]; int sp = 0; int guard = 0;\n", start);
        bp(&b, "  while (pc >= 0 && guard++ < 65536) {\n   switch (pc) {\n");
        for (u32 pc = 0; pc < 512; pc++) {
            if (!seen[pc]) continue;
            const VPI *i = (const VPI *)(ucode + pc * 4);
            bp(&b, "   case %u:\n", pc);
            emit_insn(&b, i, pc, 1);
            if (BITS(i->d3, 0, 1)) bp(&b, "  pc = -1; continue;\n");
            else bp(&b, "  pc = %u; continue;\n", pc + 1);
        }
        bp(&b, "   default: pc = -1; continue;\n   }\n  }\n");
    }
    // outputs: viewport transform in homogeneous form, window -> normalized device coordinates
    bp(&b, "  vec4 p = o[0];\n"
           "  vec3 w = p.xyz * vp_scale.xyz + vp_offset.xyz * p.w;\n"
           "  gl_Position = vec4(w.x * vp_window.x - p.w, w.y * vp_window.y - p.w, w.z * 2.0 - p.w, p.w);\n");
    for (int n = 1; n < 16; n++) bp(&b, "  v%d = o[%d];\n", n, n);
    bp(&b, "}\n");
    return b.n + 1 >= cap ? -1 : 0;
}
