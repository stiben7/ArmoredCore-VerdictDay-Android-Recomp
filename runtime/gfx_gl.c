// OpenGL 4.3 / GLES 3.2 backend for the RSX state tracker. Runs entirely on the RSX thread.
//
// Coordinate convention: render-target rows are stored in the same order as RSX memory (row 0 = top), so the
// shaders map window y straight to framebuffer y and the image is flipped only when presenting. Because this
// mirrors the picture in GL's bottom-left window space, the front-face winding is inverted (as RPCS3 does).
//
// Env: ACVD_GFX=0 disables the backend; ACVD_DUMP_FRAMES=N writes every N-th presented frame to
// run/frames/frame_NNNNN.bmp; ACVD_DUMP_SHADERS=1 writes generated GLSL to run/shaders/.
#include "rsx.h"
#include "rsx_shader.h"
#include "gl_api.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <direct.h>
#define plat_mkdir(p) _mkdir(p)
#else
#include <sys/stat.h>
#define plat_mkdir(p) mkdir(p, 0755)
#endif

#define GL_DEF(ret, name, args) ret(GLAPIENTRY *p_##name) args;
GL_FUNCS(GL_DEF)
#undef GL_DEF

#define REG(m) rsx_reg[(m) >> 2]
static float REGF(u32 m) { float f; memcpy(&f, &rsx_reg[m >> 2], 4); return f; }

static int dump_every, dump_shaders;
static u64 flips;
static GLuint fbo, vao, vbo, ibo, ubo_vc, disp_tex, dummy_tex;
static u32 ubo_gen = ~0u;

// ---------------------------------------------------------------- surfaces
#define GL_RGBA16F 0x881A
#define GL_RGBA32F 0x8814
#define GL_DEPTH_STENCIL 0x84F9
#define GL_UNSIGNED_INT_24_8 0x84FA
#define GL_HALF_FLOAT 0x140B
#define GL_PRIMITIVE_RESTART_FIXED_INDEX 0x8D69

typedef struct {
    u32 off, w, h, fmt;      // off: offset, | 1 << 31 in main memory; fmt: RSX color format (or 0x100 | depth format for depth surfaces)
    GLuint tex;
    u64 used;
    u32 pitch;               // in guest memory; 0 = swizzled
    int dirty;               // in main memory and drawn to since gfx_sync
    u64 mem;                 // color: surf_mem() when it was drawn
} Surf;
static int any_dirty;
#define MAX_SURF 512   // reflection cubes are drawn once and used for minutes: do not let them fall out
static Surf surfs[MAX_SURF];
static u64 use_clock;
static GLuint cur_att[5];

static GLenum surf_ifmt(u32 fmt, GLenum *f, GLenum *t) {
    switch (fmt) {
    case 0x100 | 1: case 0x100 | 2: *f = GL_DEPTH_STENCIL; *t = GL_UNSIGNED_INT_24_8; return GL_DEPTH24_STENCIL8;
    case 0xB: *f = GL_RGBA; *t = GL_HALF_FLOAT; return GL_RGBA16F;
    case 0xC: case 0xD: *f = GL_RGBA; *t = GL_FLOAT; return GL_RGBA32F;
    default: *f = GL_RGBA; *t = GL_UNSIGNED_BYTE; return GL_RGBA8;
    }
}

// Rendering never reaches guest video memory here, so when the memory below a target changes, the game has loaded
// something else there and the target is gone.
static u64 surf_mem(const Surf *s) {
    u64 sum = 1469598103934665603ull;
    u32 ea = rsx_ea(s->off >> 31, s->off & 0x7FFFFFFF), bpp = s->fmt == 0xB ? 8 : s->fmt == 0xC ? 16 : 4, pitch = s->pitch ? s->pitch : s->w * bpp;
    for (u32 k = 0; k < 64; k++) { sum ^= rd32(ea + (s->h * k / 64) * pitch + (s->w * ((k * 37) & 63) / 64) * bpp); sum *= 1099511628211ull; }
    return sum;
}

static Surf *surf_get(u32 off, u32 w, u32 h, u32 fmt) {
    Surf *hit = NULL, *lru = &surfs[0];
    for (int k = 0; k < MAX_SURF; k++) {
        Surf *s = &surfs[k];
        if (s->tex && s->off == off && s->fmt == fmt && s->w == w && s->h == h) { hit = s; break; }
        if (!s->tex) { if (lru->tex) lru = s; }
        else if (lru->tex && s->used < lru->used) lru = s;
    }
    if (!hit) {
        if (lru->tex) { memset(cur_att, 0xFF, sizeof cur_att); glDeleteTextures(1, &lru->tex); }
        hit = lru;
        memset(hit, 0, sizeof *hit);
        hit->off = off; hit->w = w; hit->h = h; hit->fmt = fmt;
        GLenum f, t, ifmt = surf_ifmt(fmt, &f, &t);
        glGenTextures(1, &hit->tex);
        glBindTexture(GL_TEXTURE_2D, hit->tex);
        glTexImage2D(GL_TEXTURE_2D, 0, ifmt, w, h, 0, f, t, NULL);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        LOGI("[gfx] surface %s @0x%x %ux%u fmt 0x%x%s", fmt & 0x100 ? "depth" : "color", off & 0x7FFFFFFF, w, h, fmt, off >> 31 ? " in main memory" : "");
    }
    hit->used = ++use_clock;
    return hit;
}

// the game reuses one address for targets of several sizes: prefer the size asked for, then the one drawn last
static Surf *surf_find(u32 off, u32 depth, u32 w, u32 h) {
    Surf *best = NULL;
    int fit = 0;
    for (int k = 0; k < MAX_SURF; k++) {
        Surf *s = &surfs[k];
        if (!s->tex || (s->fmt & 0x100) != depth || s->off != off) continue;
        if (!depth && s->mem != surf_mem(s)) {
            static u32 n;
            if (n++ < 20) LOGI("[gfx] surface 0x%x %ux%u dropped, its memory was written", s->off, s->w, s->h);
            memset(cur_att, 0xFF, sizeof cur_att);
            glDeleteTextures(1, &s->tex);
            s->tex = 0;
            continue;
        }
        int m = s->w == w && s->h == h;
        if (!best || m > fit || (m == fit && s->used > best->used)) { best = s; fit = m; }
    }
    return best;
}

// texture unit state: fragment shaders are translated per sampler kind (2D, cube, depth buffer read as a color)
#define GL_TEXTURE_CUBE_MAP 0x8513
#define GL_TEXTURE_CUBE_MAP_POSITIVE_X 0x8515
static int unit_on(u32 u) {
    u32 b = NV4097_SET_TEXTURE_OFFSET + 0x20 * u;
    return REG(b + 0xC) >> 31 && REG(b + 0x18) >> 16 && REG(b + 0x18) & 0xFFFF;
}
static int unit_cube(u32 u) { return unit_on(u) && REG(NV4097_SET_TEXTURE_OFFSET + 0x20 * u + 4) & 4; }
static Surf *unit_depth(u32 u) {
    u32 b = NV4097_SET_TEXTURE_OFFSET + 0x20 * u, fr = REG(b + 4), off = REG(b) & 0x7FFFFFFF, r = REG(b + 0x18);
    if (!unit_on(u) || (fr & 3) != 1 || (fr & 4) || ((fr >> 8) & 0x9F) != 0x85) return NULL;
    Surf *z = surf_find(off, 0x100, r >> 16, r & 0xFFFF), *c = surf_find(off, 0, r >> 16, r & 0xFFFF);
    return z && (!c || z->used > c->used) ? z : NULL;
}

// time spent per kind of work since the last report (gfx_prof)
static u64 pt[6], pn[6];   // 0 draw, 1 texture upload, 2 cube copy, 3 image copy, 4 shader build, 5 vertices
void gfx_prof(void) {
    LOGW("[prof]   draws %llu in %llu ms (textures %llu in %llu ms, cube faces %llu in %llu ms, %llu shaders in %llu ms, %llu k vertices), image copies %llu in %llu ms",
         (unsigned long long)pn[0], (unsigned long long)pt[0] / 1000, (unsigned long long)pn[1], (unsigned long long)pt[1] / 1000,
         (unsigned long long)pn[2], (unsigned long long)pt[2] / 1000, (unsigned long long)pn[4], (unsigned long long)pt[4] / 1000,
         (unsigned long long)pn[5] / 1000, (unsigned long long)pn[3], (unsigned long long)pt[3] / 1000);
    memset(pt, 0, sizeof pt); memset(pn, 0, sizeof pn);
}

static u32 cur_w, cur_h;
static void set_state(void);

// bind the render targets described by the surface registers; returns 0 if nothing can be drawn
static int bind_targets(void) {
    u32 fmt = REG(NV4097_SET_SURFACE_FORMAT);
    u32 w = REG(NV4097_SET_SURFACE_CLIP_HORIZONTAL) >> 16, h = REG(NV4097_SET_SURFACE_CLIP_VERTICAL) >> 16;
    if (!w || !h || w > 4096 || h > 4096) return 0;
    u32 cfmt = fmt & 0x1F, zfmt = (fmt >> 5) & 7;
    static const u32 offreg[4] = {NV4097_SET_SURFACE_COLOR_AOFFSET, NV4097_SET_SURFACE_COLOR_BOFFSET,
                                  NV4097_SET_SURFACE_COLOR_COFFSET, NV4097_SET_SURFACE_COLOR_DOFFSET};
    u32 tgt = REG(NV4097_SET_SURFACE_COLOR_TARGET), list[4], n = 0;
    switch (tgt) {
    case 1: list[n++] = 0; break;
    case 2: list[n++] = 1; break;
    case 0x13: list[n++] = 0; list[n++] = 1; break;
    case 0x17: list[n++] = 0; list[n++] = 1; list[n++] = 2; break;
    case 0x1F: list[n++] = 0; list[n++] = 1; list[n++] = 2; list[n++] = 3; break;
    default: break;
    }
    GLuint att[5] = {0};
    GLenum bufs[4];
    for (u32 k = 0; k < 4; k++) {
        if (k < n) {
            static const u32 dreg[4] = {NV4097_SET_CONTEXT_DMA_COLOR_A, NV4097_SET_CONTEXT_DMA_COLOR_B,
                                        NV4097_SET_CONTEXT_DMA_COLOR_C, NV4097_SET_CONTEXT_DMA_COLOR_D};
            u32 loc = REG(dreg[list[k]]) & 1;   // 0xFEED0001 = main memory
            Surf *s = surf_get(REG(offreg[list[k]]) | loc << 31, w, h, cfmt);
            static const u32 preg[4] = {NV4097_SET_SURFACE_PITCH_A, NV4097_SET_SURFACE_PITCH_B, NV4097_SET_SURFACE_PITCH_C, NV4097_SET_SURFACE_PITCH_D};
            s->pitch = ((fmt >> 8) & 15) == 2 ? 0 : REG(preg[list[k]]);
            if (loc) s->dirty = any_dirty = 1;
            if (memcmp(&s->tex, &cur_att[k], sizeof(GLuint))) s->mem = surf_mem(s);
            att[k] = s->tex; bufs[k] = GL_COLOR_ATTACHMENT0 + k;
        }
        else bufs[k] = GL_NONE;
    }
    if (zfmt) att[4] = surf_get(REG(NV4097_SET_SURFACE_ZETA_OFFSET), w, h, 0x100 | zfmt)->tex;
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    if (memcmp(att, cur_att, sizeof att) || w != cur_w || h != cur_h) {
        for (int k = 0; k < 4; k++) glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0 + k, GL_TEXTURE_2D, att[k], 0);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, att[4], 0);
        glDrawBuffers(4, bufs);
        memcpy(cur_att, att, sizeof att);
        cur_w = w; cur_h = h;
    }
    if (!n && !zfmt) return 0;
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) return 0;
    glViewport(0, 0, w, h);
    return 1;
}

static void set_scissor(void) {
    u32 sh = REG(NV4097_SET_SCISSOR_HORIZONTAL), sv = REG(NV4097_SET_SCISSOR_VERTICAL);
    int x = sh & 0xFFFF, w = sh >> 16, y = sv & 0xFFFF, h = sv >> 16;
    u32 vh = REG(NV4097_SET_VIEWPORT_HORIZONTAL), vv = REG(NV4097_SET_VIEWPORT_VERTICAL);
    int vx = vh & 0xFFFF, vw = vh >> 16, vy = vv & 0xFFFF, vhh = vv >> 16;
    if (vw && vhh) {   // the viewport rectangle also clips
        int x1 = x + w < vx + vw ? x + w : vx + vw, y1 = y + h < vy + vhh ? y + h : vy + vhh;
        if (vx > x) x = vx;
        if (vy > y) y = vy;
        w = x1 - x; h = y1 - y;
        if (w < 0) w = 0;
        if (h < 0) h = 0;
    }
    glEnable(GL_SCISSOR_TEST);
    glScissor(x, y, w, h);
}

// ACVD_LIST_TARGET=offset: list the draws into that color target, like the control word "draws"
volatile int gfx_list;
static u32 list_target;
static int listing(void) { return gfx_list == 2 || (list_target && REG(NV4097_SET_SURFACE_COLOR_AOFFSET) == list_target); }

void gfx_clear(u32 mask) {
    if (listing()) LOGW("[draw] clear mask 0x%x color 0x%x target 0x%x", mask, REG(NV4097_SET_COLOR_CLEAR_VALUE), REG(NV4097_SET_SURFACE_COLOR_AOFFSET));
    if (!bind_targets()) return;
    set_scissor();
    GLbitfield bits = 0;
    if (mask & 0xF0) {
        u32 c = REG(NV4097_SET_COLOR_CLEAR_VALUE);
        glColorMask(!!(mask & 0x10), !!(mask & 0x20), !!(mask & 0x40), !!(mask & 0x80));
        glClearColor(((c >> 16) & 255) / 255.0f, ((c >> 8) & 255) / 255.0f, (c & 255) / 255.0f, (c >> 24) / 255.0f);
        bits |= GL_COLOR_BUFFER_BIT;
    }
    u32 z = REG(NV4097_SET_ZSTENCIL_CLEAR_VALUE);
    u32 zfmt = (REG(NV4097_SET_SURFACE_FORMAT) >> 5) & 7;
    if ((mask & 1) && zfmt) {
        glDepthMask(GL_TRUE);
        extern void (GLAPIENTRY *p_glClearDepthf)(GLfloat);
        float d = zfmt == 1 ? (z & 0xFFFF) / 65535.0f : (z >> 8) / 16777215.0f;
        if (p_glClearDepthf) p_glClearDepthf(d);
        bits |= GL_DEPTH_BUFFER_BIT;
    }
    if ((mask & 2) && zfmt == 2) {
        glStencilMask(0xFF);
        glClearStencil(z & 0xFF);
        bits |= GL_STENCIL_BUFFER_BIT;
    }
    if (bits) glClear(bits);
}
void(GLAPIENTRY *p_glClearDepthf)(GLfloat);

// ---------------------------------------------------------------- shaders
static const char *glsl_header(void) {
    return glplat_is_es() ? "#version 320 es\nprecision highp float;\nprecision highp int;\nprecision highp sampler2D;\n"
                          : "#version 430 core\n";
}

static GLuint compile(GLenum type, const char *body, const char *tag) {
    const char *src[2] = {glsl_header(), body};
    GLuint s = glCreateShader(type);
    glShaderSource(s, 2, src, NULL);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (dump_shaders || !ok) {
        char path[128];
        snprintf(path, sizeof path, "run/shaders/%s.%s", tag, type == GL_VERTEX_SHADER ? "vert" : "frag");
        FILE *f = fopen(path, "wb");
        if (f) { fputs(src[0], f); fputs(body, f); fclose(f); }
    }
    if (!ok) {
        char log[2048] = "";
        glGetShaderInfoLog(s, sizeof log, NULL, log);
        LOGW("[gfx] %s shader %s failed to compile: %s", type == GL_VERTEX_SHADER ? "vertex" : "fragment", tag, log);
        glDeleteShader(s);
        return 0;
    }
    return s;
}

typedef struct {
    u64 vkey, fkey;
    GLuint prog;          // 0 = failed
    int used;
    FPInfo fp;
    u32 vp_inputs;
    GLint l_fc, l_tex_scale, l_alpha, l_scale, l_offset, l_window, l_branch;
} Prog;
#define PROG_SLOTS 4096
static Prog progs[PROG_SLOTS];

static u64 fnv(const void *p, size_t n, u64 h) {
    const u8 *b = p;
    while (n--) { h ^= *b++; h *= 1099511628211ull; }
    return h;
}

static char vsrc[1 << 18], fsrc[1 << 18];

// Shader debugging, control word "fpedit": build all programs again. run/edit_<fkey>.txt holds GLSL that is put into that
// fragment program: "@N" on the first line = before slot N, otherwise after the whole program.
volatile int gfx_fpedit;
static void edit_fs(u64 fkey) {
    char path[64], txt[4096];
    snprintf(path, sizeof path, "run/edit_%016llx.txt", (unsigned long long)fkey);
    FILE *f = fopen(path, "rb");
    if (!f) return;
    size_t n = fread(txt, 1, sizeof txt - 2, f), m;
    fclose(f);
    txt[n] = '\n'; txt[n + 1] = 0;
    char mark[32] = "  prog();\n", *at, *t = txt;
    if (*t == '@') { snprintf(mark, sizeof mark, "  // slot %d:", atoi(t + 1)); t = strchr(t, '\n') + 1; }
    if (!(at = strstr(fsrc, mark))) { LOGW("[gfx] %s: no place \"%s\"", path, mark); return; }
    if (*txt != '@') at += strlen(mark);
    m = strlen(t);
    if (strlen(fsrc) + m + 1 > sizeof fsrc) return;
    memmove(at + m, at, strlen(at) + 1);
    memcpy(at, t, m);
    LOGW("[gfx] %s used", path);
}

static Prog *get_program(void) {
    if (gfx_fpedit) {
        gfx_fpedit = 0;
        for (u32 k = 0; k < PROG_SLOTS; k++) if (progs[k].prog) glDeleteProgram(progs[k].prog);
        memset(progs, 0, sizeof progs);
    }
    // vertex program key: start + the words up to the first end bit
    u32 start = REG(NV4097_SET_TRANSFORM_PROGRAM_START) & 511, end = start;
    while (end < 511 && !(rsx_vp_ucode[end * 4 + 3] & 1)) end++;
    u64 vkey = fnv(&rsx_vp_ucode[start * 4], (end - start + 1) * 16, 1469598103934665603ull ^ start);
    u32 sp = REG(NV4097_SET_SHADER_PROGRAM);
    u32 fea = rsx_ea((sp & 3) - 1, sp & ~3u);
    u32 ctrl = REG(NV4097_SET_SHADER_CONTROL);
    FPInfo fi;
    if (rsx_fp_scan(fea, &fi)) return NULL;
    u64 dims = 0;
    for (u32 u = 0; u < 16; u++)
        if (fi.tex_mask >> u & 1) dims |= unit_cube(u) ? 1ull << (32 + u) : unit_depth(u) ? 1ull << (48 + u) : 0;
    u64 fkey = (fi.hash ^ ((u64)(ctrl & 0x4E) << 56)) + (dims >> 32) * 0x9E3779B97F4A7C15ull;
    u32 slot = (u32)((vkey * 31 + fkey) % PROG_SLOTS);
    for (u32 k = 0; k < PROG_SLOTS; k++) {
        Prog *p = &progs[(slot + k) % PROG_SLOTS];
        if (p->used && p->vkey == vkey && p->fkey == fkey) return p->prog ? p : NULL;
        if (!p->used) {
            p->used = 1; p->vkey = vkey; p->fkey = fkey; p->prog = 0;
            char tag[64];
            snprintf(tag, sizeof tag, "%016llx_%016llx", (unsigned long long)vkey, (unsigned long long)fkey);
            u32 ninsn;
            u64 t0 = plat_usec();
            if (rsx_vp_translate(rsx_vp_ucode, start, vsrc, sizeof vsrc, &p->vp_inputs, &ninsn) ||
                rsx_fp_translate(fea, ctrl, dims, fsrc, sizeof fsrc, &p->fp)) {
                LOGW("[gfx] shader translation overflow (%s)", tag);
                return NULL;
            }
            if (dump_shaders) edit_fs(fkey);
            if (rsx_split_regs(vsrc, sizeof vsrc) || rsx_split_regs(fsrc, sizeof fsrc)) { LOGW("[gfx] shader registers (%s)", tag); return NULL; }
            GLuint vs = compile(GL_VERTEX_SHADER, vsrc, tag), fs = compile(GL_FRAGMENT_SHADER, fsrc, tag);
            if (!vs || !fs) return NULL;
            GLuint pr = glCreateProgram();
            glAttachShader(pr, vs);
            glAttachShader(pr, fs);
            glLinkProgram(pr);
            glDeleteShader(vs);
            glDeleteShader(fs);
            GLint ok = 0;
            glGetProgramiv(pr, GL_LINK_STATUS, &ok);
            if (!ok) {
                char log[2048] = "";
                glGetProgramInfoLog(pr, sizeof log, NULL, log);
                LOGW("[gfx] program %s failed to link: %s", tag, log);
                glDeleteProgram(pr);
                return NULL;
            }
            glUseProgram(pr);
            GLuint bi = glGetUniformBlockIndex(pr, "VPConst");
            if (bi != 0xFFFFFFFFu) glUniformBlockBinding(pr, bi, 0);
            for (u32 u = 0; u < 16; u++) {
                char nm[16];
                snprintf(nm, sizeof nm, "tex%u", u);
                GLint l = glGetUniformLocation(pr, nm);
                if (l >= 0) glUniform1i(l, u);
            }
            p->l_fc = glGetUniformLocation(pr, "fc");
            p->l_tex_scale = glGetUniformLocation(pr, "tex_scale");
            p->l_alpha = glGetUniformLocation(pr, "fp_alpha");
            p->l_scale = glGetUniformLocation(pr, "vp_scale");
            p->l_offset = glGetUniformLocation(pr, "vp_offset");
            p->l_window = glGetUniformLocation(pr, "vp_window");
            p->l_branch = glGetUniformLocation(pr, "branch_bits");
            p->prog = pr;
            pt[4] += plat_usec() - t0; pn[4]++;
            static int nprog;
            LOGI("[gfx] program %d: vp %u insns @%u, fp %u bytes, %u consts, tex 0x%x", ++nprog, ninsn, start, p->fp.size,
                 p->fp.nconst, p->fp.tex_mask);
            return p;
        }
    }
    return NULL;
}

// ---------------------------------------------------------------- textures
typedef struct {
    u32 ea, fmt, w, h, pitch, remap, cube, levels;
    u32 cs_fmt;              // cube copied from render targets: their format + 1
    u64 sum;
    GLuint tex;
    u64 used;
} Tex;
#define MAX_TEX 512
static Tex texs[MAX_TEX];
static u8 *tex_buf;
static size_t tex_buf_cap;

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

static GLint wrap_mode(u32 v) {
    switch (v) { case 1: return GL_REPEAT; case 2: return GL_MIRRORED_REPEAT; case 4: case 7: return GL_CLAMP_TO_BORDER; default: return GL_CLAMP_TO_EDGE; }
}

// one image (a mip level of a face) in guest memory: pitch between rows (of blocks for DXT), total size
static u32 img_pitch(u32 f, int ln, u32 w, u32 pitch) {
    if (ln && pitch) return pitch;
    return f >= 0x86 && f <= 0x88 ? (w + 3) / 4 * (f == 0x86 ? 8 : 16) : w * tex_bpp(f);
}
static u32 img_rows(u32 f, u32 h) { return f >= 0x86 && f <= 0x88 ? (h + 3) / 4 : h; }

static void remap_px(u32 remap, const u8 in[4], u8 *px) {   // A,R,G,B -> R,G,B,A
    u8 r[4];
    for (int c = 0; c < 4; c++) {
        u32 op = (remap >> (8 + 2 * c)) & 3;
        r[c] = op == 0 ? 0 : op == 1 ? 255 : in[(remap >> (2 * c)) & 3];
    }
    px[0] = r[1]; px[1] = r[2]; px[2] = r[3]; px[3] = r[0];
}

static void upload(GLenum target, u32 level, u32 f, int ln, u32 ea, u32 w, u32 h, u32 pitch, u32 remap) {
    size_t need = (size_t)w * h * 8;
    if (need > tex_buf_cap) { tex_buf_cap = need; tex_buf = realloc(tex_buf, need); }
    u8 *o = tex_buf;
    u32 bpp = tex_bpp(f), lw = ilog2(w), lh = ilog2(h);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    if (f == 0x9A) {   // half floats keep their range
        u16 *d = (u16 *)o;
        for (u32 y = 0; y < h; y++)
            for (u32 x = 0; x < w; x++) {
                u32 p = ln ? ea + y * pitch + x * 8 : ea + morton(x, y, lw, lh) * 8;
                for (int c = 0; c < 4; c++) *d++ = rd16(p + 2 * c);
            }
        glTexImage2D(target, level, GL_RGBA16F, w, h, 0, GL_RGBA, GL_HALF_FLOAT, o);
        return;
    }
    if (f >= 0x86 && f <= 0x88) {
        decode_dxt(f, ea, w, h, pitch, o);
        if ((remap & 0xFFFF) != 0xAAE4)
            for (u32 k = 0; k < w * h; k++) {
                u8 *px = o + 4 * k, in[4] = {px[3], px[0], px[1], px[2]};
                remap_px(remap, in, px);
            }
    } else {
        for (u32 y = 0; y < h; y++)
            for (u32 x = 0; x < w; x++) {
                u8 in[4];
                texel(f, ln ? ea + y * pitch + x * bpp : ea + morton(x, y, lw, lh) * bpp, in);
                remap_px(remap, in, o + (y * w + x) * 4);
            }
    }
    glTexImage2D(target, level, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, o);
}

static u32 morton(u32 x, u32 y, u32 lw, u32 lh);
static u32 ilog2(u32 v);
// Before the GPU tells the CPU that it is done (label, reference): render targets in main memory go to guest memory,
// because the game reads them there (the paint of an AC is drawn, then compressed to DXT). Targets in video memory are
// only used as textures or copied with the 2D engine.
void gfx_sync(void) {
    static GLuint sf;
    static u8 *px;
    if (!any_dirty) return;
    any_dirty = 0;
    for (int k = 0; k < MAX_SURF; k++) {
        Surf *s = &surfs[k];
        if (!s->tex || !s->dirty) continue;
        s->dirty = 0;
        if ((s->fmt != 8 && s->fmt != 5) || s->w > 2048 || s->h > 2048 || (s->pitch && s->pitch < s->w * 4)) {
            static int warned;
            if (!warned++) LOGW("[gfx] target in main memory not written back: format 0x%x, %ux%u pitch %u", s->fmt, s->w, s->h, s->pitch);
            continue;
        }
        u32 ea = rsx_ea(s->off >> 31, s->off & 0x7FFFFFFF), lw = ilog2(s->w), lh = ilog2(s->h);
        if (!px) px = malloc(2048 * 2048 * 4);
        if (!sf) glGenFramebuffers(1, &sf);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, sf);
        glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s->tex, 0);
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glReadPixels(0, 0, s->w, s->h, GL_RGBA, GL_UNSIGNED_BYTE, px);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        for (u32 y = 0; y < s->h; y++)
            for (u32 x = 0; x < s->w; x++) {
                const u8 *o = px + (y * s->w + x) * 4;
                u8 *g = G + ea + (s->pitch ? y * s->pitch + x * 4 : morton(x, y, lw, lh) * 4);
                g[0] = o[3]; g[1] = o[0]; g[2] = o[1]; g[3] = o[2];
            }
        s->mem = surf_mem(s);
        static u32 n;
        if (n++ < 40) LOGI("[gfx] surface 0x%x %ux%u written to memory (pitch %u)", ea, s->w, s->h, s->pitch);
    }
}

// copy a render target into one face of a cube map (reflection maps are drawn face by face)
static void cube_from_surf(GLuint cube, GLenum face, u32 level, Surf *s) {
    static GLuint f2[2];
    if (!f2[0]) glGenFramebuffers(2, f2);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, f2[0]);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s->tex, 0);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, f2[1]);
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, face, cube, level);
    glDisable(GL_SCISSOR_TEST);
    GLboolean m = 1;
    glColorMask(m, m, m, m);
    glBlitFramebuffer(0, 0, s->w, s->h, 0, 0, s->w, s->h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    set_state();
}

// bind texture unit u; returns the coordinate scale for unnormalized textures in sc
static void bind_texture(u32 u, float sc[4]) {
    static GLuint dummy_cube;
    u32 base = NV4097_SET_TEXTURE_OFFSET + 0x20 * u;
    u32 off = REG(base) & 0x7FFFFFFF, fr = REG(base + 4), remap = REG(base + 0x10);
    u32 rect = REG(base + 0x18), addr = REG(base + 8), filt = REG(base + 0x14);
    u32 w = rect >> 16, h = rect & 0xFFFF, fmt = (fr >> 8) & 0xFF, f = fmt & ~0x60u, loc = (fr & 3) - 1;
    u32 pitch = REG(NV4097_SET_TEXTURE_CONTROL3 + 4 * u) & 0xFFFFF, want = (fr >> 16) & 15;
    int cube = unit_cube(u), ln = (fmt & 0x20) != 0;
    GLenum target = cube ? GL_TEXTURE_CUBE_MAP : GL_TEXTURE_2D;
    sc[0] = sc[1] = sc[2] = sc[3] = 1.0f;
    if (fmt & 0x40) { sc[0] = w ? 1.0f / w : 1; sc[1] = h ? 1.0f / h : 1; }   // unnormalized coordinates
    glActiveTexture(GL_TEXTURE0 + u);
    if (!dummy_cube) {
        static const u8 grey[4] = {64, 64, 64, 255};
        glGenTextures(1, &dummy_cube);
        glBindTexture(GL_TEXTURE_CUBE_MAP, dummy_cube);
        for (int k = 0; k < 6; k++) glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + k, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, grey);
        glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAX_LEVEL, 0);
    }
    if (!unit_on(u) || w > 4096 || h > 4096 || (!cube && ((fr >> 4) & 15) == 3)) {
        static u32 n;
        if (((fr >> 4) & 15) == 3 && n++ < 8) LOGW("[gfx] unit %u: volume texture not supported (format 0x%x, %ux%u)", u, fr, w, h);
        glBindTexture(target, cube ? dummy_cube : dummy_tex);
        return;
    }
    u32 ea = rsx_ea(loc, off), levels = 1;
    GLuint gt = 0;
    Surf *z = unit_depth(u), *rt = loc == 0 && !cube && !z ? surf_find(off, 0, w, h) : z;
    if (rt) {
        gt = rt->tex;   // render to texture
        if (fmt & 0x40) { sc[0] = 1.0f / rt->w; sc[1] = 1.0f / rt->h; }
    } else {
        // layout: mip levels one after the other, the faces of a cube aligned to 128 bytes
        u32 loff[16], size = 0;
        if (!want) want = 1;
        for (levels = 0; levels < want; levels++) {
            u32 lw = w >> levels, lh = h >> levels;
            if (!lw && !lh) break;
            if (!lw) lw = 1;
            if (!lh) lh = 1;
            loff[levels] = size;
            size += img_pitch(f, ln, lw, pitch) * img_rows(f, lh);
        }
        u32 fstride = (size + 127) & ~127u, faces = cube ? 6 : 1;
        if ((u64)ea + (u64)fstride * faces > 0x100000000ull) { glBindTexture(target, cube ? dummy_cube : dummy_tex); return; }
        // checksum: up to 2048 words spread over the image; for a rendered cube, when its faces were last drawn
        u64 sum = 1469598103934665603ull;
        Surf *cs = cube && loc == 0 ? surf_find(off, 0, w, h) : NULL;
        if (cs) {
            for (u32 k = 0; k < 6; k++)
                for (u32 l = 0; l < levels; l++) {
                    Surf *s = surf_find(off + k * fstride + loff[l], 0, w >> l ? w >> l : 1, h >> l ? h >> l : 1);
                    if (s) { sum ^= s->used; sum *= 1099511628211ull; }
                }
        } else {
            u32 total = fstride * faces - (fstride - size), step = total / 2048 & ~3u;
            if (step < 4) step = 4;
            for (u32 o = 0; o + 4 <= total; o += step) { sum ^= rd32(ea + o); sum *= 1099511628211ull; }
        }
        Tex *t = NULL, *lru = &texs[0];
        for (int k = 0; k < MAX_TEX; k++) {
            Tex *c = &texs[k];
            if (c->tex && c->ea == ea && c->fmt == fmt && c->w == w && c->h == h && c->pitch == pitch && c->remap == remap &&
                c->cube == (u32)cube && c->levels == levels) { t = c; break; }
            if (!c->tex) { if (lru->tex) lru = c; }
            else if (lru->tex && c->used < lru->used) lru = c;
        }
        if (!t) {
            t = lru;
            if (t->tex) glDeleteTextures(1, &t->tex);
            glGenTextures(1, &t->tex);
            LOGI("[gfx] texture unit %u @0x%x (%s) fmt 0x%x %ux%u pitch %u remap 0x%x%s, %u levels", u, off, loc ? "main" : "local", fmt, w, h,
                 pitch, remap, cube ? " cube" : "", levels);
            t->ea = ea; t->fmt = fmt; t->w = w; t->h = h; t->pitch = pitch; t->remap = remap; t->cube = cube; t->levels = levels; t->sum = ~sum; t->cs_fmt = 0;
        }
        t->used = ++use_clock;
        glBindTexture(target, t->tex);
        if (t->sum != sum) {
            t->sum = sum;
            glTexParameteri(target, GL_TEXTURE_MAX_LEVEL, levels - 1);
            if (cs && t->cs_fmt != cs->fmt + 1) {   // a level can only be a copy target when all faces and levels exist
                GLenum tf, tt, ti = surf_ifmt(cs->fmt, &tf, &tt);
                for (u32 k = 0; k < 6; k++)
                    for (u32 l = 0; l < levels; l++)
                        glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + k, l, ti, w >> l ? w >> l : 1, h >> l ? h >> l : 1, 0, tf, tt, NULL);
            }
            t->cs_fmt = cs ? cs->fmt + 1 : 0;
            for (u32 k = 0; k < faces; k++)
                for (u32 l = 0; l < levels; l++) {
                    u32 lw = w >> l ? w >> l : 1, lh = h >> l ? h >> l : 1, o = k * fstride + loff[l];
                    GLenum face = cube ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + k : GL_TEXTURE_2D;
                    Surf *s = cs ? surf_find(off + o, 0, lw, lh) : NULL;
                    u64 t0 = plat_usec();
                    int cp = s && s->w == lw && s->h == lh;
                    if (cp) cube_from_surf(t->tex, face, l, s);
                    else if (!cs) upload(face, l, f, ln, ea + o, lw, lh, img_pitch(f, ln, lw, pitch), remap);
                    pt[cp ? 2 : 1] += plat_usec() - t0; pn[cp ? 2 : 1]++;
                }
        }
        gt = t->tex;
    }
    glBindTexture(target, gt);
    glTexParameteri(target, GL_TEXTURE_WRAP_S, cube ? GL_CLAMP_TO_EDGE : wrap_mode(addr & 15));
    glTexParameteri(target, GL_TEXTURE_WRAP_T, cube ? GL_CLAMP_TO_EDGE : wrap_mode((addr >> 8) & 15));
    u32 mag = (filt >> 24) & 7, mn = (filt >> 16) & 0xFF;
    static const GLenum mips[4] = {0x2700, 0x2701, 0x2702, 0x2703};   // NEAREST/LINEAR_MIPMAP_NEAREST, ..._LINEAR
    glTexParameteri(target, GL_TEXTURE_MAG_FILTER, z || mag == 1 ? GL_NEAREST : GL_LINEAR);
    glTexParameteri(target, GL_TEXTURE_MIN_FILTER, z ? GL_NEAREST : levels > 1 && mn >= 3 && mn <= 6 ? mips[mn - 3] :
                    (mn == 1 || mn == 3 || mn == 5) ? GL_NEAREST : GL_LINEAR);
}

// ---------------------------------------------------------------- vertex fetch
static float *vbuf;
static size_t vbuf_cap;
static u32 *ebuf;
static size_t ebuf_cap;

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
static u32 type_size(u32 type) { return type == 2 ? 4 : type == 4 || type == 7 ? 1 : type == 6 ? 4 : 2; }

static GLenum gl_prim(u32 p) {
    switch (p) {
    case 1: return GL_POINTS; case 2: return GL_LINES; case 3: return GL_LINE_LOOP; case 4: return GL_LINE_STRIP;
    case 5: return GL_TRIANGLES; case 6: case 9: return GL_TRIANGLE_STRIP; case 7: case 10: return GL_TRIANGLE_FAN;
    case 8: return GL_TRIANGLES;
    default: return GL_TRIANGLES;
    }
}

static GLenum blend_eq(u32 e) {
    switch (e) { case 0x8007: case 0x8008: case 0x800A: case 0x800B: return e; default: return GL_FUNC_ADD; }
}

static void set_state(void) {
    // depth / stencil
    if (REG(NV4097_SET_DEPTH_TEST_ENABLE)) glEnable(GL_DEPTH_TEST); else glDisable(GL_DEPTH_TEST);
    glDepthFunc(REG(NV4097_SET_DEPTH_FUNC) ? REG(NV4097_SET_DEPTH_FUNC) : GL_LESS);
    glDepthMask(REG(NV4097_SET_DEPTH_MASK) ? GL_TRUE : GL_FALSE);
    if (REG(NV4097_SET_STENCIL_TEST_ENABLE)) {
        glEnable(GL_STENCIL_TEST);
        glStencilFunc(REG(NV4097_SET_STENCIL_FUNC), REG(NV4097_SET_STENCIL_FUNC_REF), REG(NV4097_SET_STENCIL_FUNC_MASK));
        glStencilOp(REG(NV4097_SET_STENCIL_OP_FAIL), REG(NV4097_SET_STENCIL_OP_ZFAIL), REG(NV4097_SET_STENCIL_OP_ZPASS));
        glStencilMask(REG(NV4097_SET_STENCIL_MASK));
    } else glDisable(GL_STENCIL_TEST);
    // blending
    if (REG(NV4097_SET_BLEND_ENABLE) & 1) {
        glEnable(GL_BLEND);
        u32 sf = REG(NV4097_SET_BLEND_FUNC_SFACTOR), df = REG(NV4097_SET_BLEND_FUNC_DFACTOR), eq = REG(NV4097_SET_BLEND_EQUATION);
        glBlendFuncSeparate(sf & 0xFFFF, df & 0xFFFF, sf >> 16, df >> 16);
        glBlendEquationSeparate(blend_eq(eq & 0xFFFF), blend_eq(eq >> 16));
        u32 bc = REG(NV4097_SET_BLEND_COLOR);
        glBlendColor(((bc >> 16) & 255) / 255.0f, ((bc >> 8) & 255) / 255.0f, (bc & 255) / 255.0f, (bc >> 24) / 255.0f);
    } else glDisable(GL_BLEND);
    u32 cm = REG(NV4097_SET_COLOR_MASK);
    glColorMask(!!(cm & 0x10000), !!(cm & 0x100), !!(cm & 1), !!(cm & 0x1000000));
    // culling (winding inverted, see top of file)
    if (REG(NV4097_SET_CULL_FACE_ENABLE)) {
        glEnable(GL_CULL_FACE);
        glCullFace(REG(NV4097_SET_CULL_FACE) ? REG(NV4097_SET_CULL_FACE) : GL_BACK);
    } else glDisable(GL_CULL_FACE);
    u32 ff = REG(NV4097_SET_FRONT_FACE);
    glFrontFace((ff ? ff : GL_CCW) ^ 1);
    set_scissor();
}

// control word "draws": list every draw of the next frame

static void list_draw(const RsxDraw *d, const Prog *p, u32 vmin, u32 vmax, u32 total) {
    static const u32 offs[2] = {NV4097_SET_SURFACE_COLOR_AOFFSET, NV4097_SET_SURFACE_ZETA_OFFSET};
    u32 fmt = REG(NV4097_SET_VERTEX_DATA_ARRAY_FORMAT), ar = REG(NV4097_SET_VERTEX_DATA_ARRAY_OFFSET), t = fmt & 15, sz = (fmt >> 4) & 15;
    float v[4] = {0};
    if (sz) fetch(t, sz, rsx_ea(ar >> 31, ar & 0x7FFFFFFF) + REG(0x1738) + vmin * ((fmt >> 8) & 0xFF), v);
    LOGW("[draw] %ux%u c 0x%x z 0x%x | prim %u idx %d n %u (%u ranges) v %u..%u | vp %016llx fp %016llx in 0x%x | a0 t%u s%u st%u @%x (%g %g %g %g) | cull %u/%x/%x z %u/%x/%u blend %u mask %x at %u",
         cur_w, cur_h, REG(offs[0]), REG(offs[1]), d->prim, d->indexed, total, d->nranges, vmin, vmax, (unsigned long long)p->vkey, (unsigned long long)p->fkey,
         p->vp_inputs, t, sz, (fmt >> 8) & 0xFF, ar, v[0], v[1], v[2], v[3], REG(NV4097_SET_CULL_FACE_ENABLE), REG(NV4097_SET_CULL_FACE),
         REG(NV4097_SET_FRONT_FACE), REG(NV4097_SET_DEPTH_TEST_ENABLE), REG(NV4097_SET_DEPTH_FUNC), REG(NV4097_SET_DEPTH_MASK),
         REG(NV4097_SET_BLEND_ENABLE) & 1, REG(NV4097_SET_COLOR_MASK), REG(NV4097_SET_ALPHA_TEST_ENABLE));
}

// control word "draws": the textures (with the average of level 0) and constants of the draw just listed
static void list_inputs(const Prog *p) {
    static GLuint lf;
    static float px[256 * 256 * 4];
    GLint old = 0;
    glGetIntegerv(0x8CA6 /* DRAW_FRAMEBUFFER_BINDING */, &old);
    if (!lf) glGenFramebuffers(1, &lf);
    for (u32 u = 0; u < 16; u++) {
        if (!(p->fp.tex_mask >> u & 1)) continue;
        u32 base = NV4097_SET_TEXTURE_OFFSET + 0x20 * u, off = REG(base) & 0x7FFFFFFF, rect = REG(base + 0x18), fr = REG(base + 4);
        int cube = unit_cube(u);
        u32 w = rect >> 16, h = rect & 0xFFFF, n = w < 256 ? w : 256, m = h < 256 ? h : 256;
        GLint t = 0;
        glActiveTexture(GL_TEXTURE0 + u);
        glGetIntegerv(cube ? 0x8514 : 0x8069 /* TEXTURE_BINDING_CUBE_MAP / _2D */, &t);
        double sum[4] = {0};
        glBindFramebuffer(GL_FRAMEBUFFER, lf);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, cube ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + 2 : GL_TEXTURE_2D, t, 0);
        int ok = n && m && glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
        if (ok) {
            glReadPixels((w - n) / 2, (h - m) / 2, n, m, GL_RGBA, GL_FLOAT, px);
            for (u32 k = 0; k < n * m * 4; k++) sum[k & 3] += px[k];
        }
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
        LOGW("[draw]   tex%u @0x%x/%u fmt 0x%x %ux%u remap 0x%x ctl0 0x%x%s%s%s mean %.3f %.3f %.3f %.3f%s", u, off, fr & 3, fr, w, h, REG(base + 0x10), REG(base + 12),
             cube ? " cube" : "", unit_depth(u) ? " depth" : "", !cube && surf_find(off, 0, w, h) ? " surface" : "",
             sum[0] / (n * m + 1e-9), sum[1] / (n * m + 1e-9), sum[2] / (n * m + 1e-9), sum[3] / (n * m + 1e-9), ok ? "" : " (unreadable)");
    }
    glBindFramebuffer(GL_FRAMEBUFFER, old);
    u32 sp = REG(NV4097_SET_SHADER_PROGRAM), fea = rsx_ea((sp & 3) - 1, sp & ~3u);
    char b[4096]; int k = 0;
    for (u32 i = 0; i < p->fp.nconst && k < 3900; i++) {
        float f[4];
        for (int c = 0; c < 4; c++) { u32 w = rd32(fea + p->fp.const_off[i] + 4 * c); w = (w << 16) | (w >> 16); memcpy(&f[c], &w, 4); }
        k += snprintf(b + k, sizeof b - k, " fc%u(%g %g %g %g)", i, f[0], f[1], f[2], f[3]);
    }
    if (k) LOGW("[draw]  %s", b);
}

static void draw(const RsxDraw *d) {
    if (d->indexed == 2) {
        static int once;
        if (!once++) LOGW("[gfx] inline vertex arrays not supported yet");
        return;
    }
#define DROP(why) do { if (listing()) LOGW("[draw] DROPPED (%s): prim %u idx %d ranges %u n %u, target sel 0x%x fmt 0x%x clip %x/%x c 0x%x z 0x%x fp 0x%x", why, \
    d->prim, d->indexed, d->nranges, d->nranges ? d->count[0] : 0, REG(NV4097_SET_SURFACE_COLOR_TARGET), REG(NV4097_SET_SURFACE_FORMAT), \
    REG(NV4097_SET_SURFACE_CLIP_HORIZONTAL), REG(NV4097_SET_SURFACE_CLIP_VERTICAL), REG(NV4097_SET_SURFACE_COLOR_AOFFSET), \
    REG(NV4097_SET_SURFACE_ZETA_OFFSET), REG(NV4097_SET_SHADER_PROGRAM)); return; } while (0)
    if (!bind_targets()) DROP("target");
    Prog *p = get_program();
    if (!p) DROP("program");
    glUseProgram(p->prog);
    set_state();

    // vertex range
    u32 vmin = ~0u, vmax = 0;
    u32 isz = d->index_type == 1 ? 2 : 4;
    int restart = (REG(0x1DAC) & 1) != 0;
    u32 restart_idx = REG(0x1DB0);
    u32 total = 0;
    for (u32 r = 0; r < d->nranges; r++) total += d->count[r];
    if (!total || total > 4000000) DROP("count");
    if (d->indexed) {
        if ((size_t)total * 6 > ebuf_cap) { ebuf_cap = (size_t)total * 6; ebuf = realloc(ebuf, ebuf_cap * 4); }
        u32 n = 0;
        for (u32 r = 0; r < d->nranges; r++)
            for (u32 k = 0; k < d->count[r]; k++) {
                u32 a = d->index_ea + (d->first[r] + k) * isz;
                u32 v = isz == 2 ? rd16(a) : rd32(a);
                if (restart && v == restart_idx) { ebuf[n++] = 0xFFFFFFFFu; continue; }
                if (v < vmin) vmin = v;
                if (v > vmax) vmax = v;
                ebuf[n++] = v;
            }
        if (vmin == ~0u) DROP("no vertices");
    } else {
        for (u32 r = 0; r < d->nranges; r++) {
            if (d->first[r] < vmin) vmin = d->first[r];
            if (d->first[r] + d->count[r] - 1 > vmax) vmax = d->first[r] + d->count[r] - 1;
        }
    }
    u32 nv = vmax - vmin + 1;
    if (listing()) list_draw(d, p, vmin, vmax, total);
    if (nv > 2000000) DROP("range");
    pn[5] += nv;

    // convert the attributes the program reads into one float4 buffer
    u32 nattr = 0, attr_at[16];
    for (u32 n = 0; n < 16; n++) {
        if (!(p->vp_inputs >> n & 1)) { glDisableVertexAttribArray(n); continue; }
        u32 fmt = REG(NV4097_SET_VERTEX_DATA_ARRAY_FORMAT + 4 * n);
        u32 type = fmt & 15, size = (fmt >> 4) & 15, stride = (fmt >> 8) & 0xFF;
        if (!size) {
            glDisableVertexAttribArray(n);
            u32 c = NV4097_SET_VERTEX_DATA4F_M + 16 * n;
            glVertexAttrib4f(n, REGF(c), REGF(c + 4), REGF(c + 8), REGF(c + 12));
            continue;
        }
        u32 ar = REG(NV4097_SET_VERTEX_DATA_ARRAY_OFFSET + 4 * n);
        u32 ea = rsx_ea(ar >> 31, ar & 0x7FFFFFFF) + REG(0x1738);
        if (!stride) {
            float v[4];
            fetch(type, size, ea, v);
            glDisableVertexAttribArray(n);
            glVertexAttrib4f(n, v[0], v[1], v[2], v[3]);
            continue;
        }
        (void)type_size;
        attr_at[n] = nattr++;
    }
    size_t need = (size_t)nattr * nv * 4;
    if (need > vbuf_cap) { vbuf_cap = need; vbuf = realloc(vbuf, need * 4); }
    for (u32 n = 0; n < 16; n++) {
        if (!(p->vp_inputs >> n & 1)) continue;
        u32 fmt = REG(NV4097_SET_VERTEX_DATA_ARRAY_FORMAT + 4 * n);
        u32 type = fmt & 15, size = (fmt >> 4) & 15, stride = (fmt >> 8) & 0xFF;
        if (!size || !stride) continue;
        u32 ar = REG(NV4097_SET_VERTEX_DATA_ARRAY_OFFSET + 4 * n);
        u32 ea = rsx_ea(ar >> 31, ar & 0x7FFFFFFF) + REG(0x1738);
        float *dst = vbuf + (size_t)attr_at[n] * nv * 4;
        for (u32 v = 0; v < nv; v++) fetch(type, size, ea + (vmin + v) * stride, dst + v * 4);
    }
    glBindVertexArray(vao);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, need * 4, vbuf, GL_STREAM_DRAW);
    for (u32 n = 0; n < 16; n++) {
        if (!(p->vp_inputs >> n & 1)) continue;
        u32 fmt = REG(NV4097_SET_VERTEX_DATA_ARRAY_FORMAT + 4 * n);
        if (!((fmt >> 4) & 15) || !((fmt >> 8) & 0xFF)) continue;
        glEnableVertexAttribArray(n);
        glVertexAttribPointer(n, 4, GL_FLOAT, GL_FALSE, 16, (const void *)((size_t)attr_at[n] * nv * 16));
    }

    // uniforms
    if (ubo_gen != rsx_vp_const_gen) {
        glBindBuffer(GL_UNIFORM_BUFFER, ubo_vc);
        glBufferData(GL_UNIFORM_BUFFER, 468 * 16, rsx_vp_const, GL_STREAM_DRAW);
        ubo_gen = rsx_vp_const_gen;
    }
    glBindBufferBase(GL_UNIFORM_BUFFER, 0, ubo_vc);
    float v4[4];
    for (int k = 0; k < 4; k++) v4[k] = REGF(NV4097_SET_VIEWPORT_SCALE + 4 * k);
    glUniform4fv(p->l_scale, 1, v4);
    for (int k = 0; k < 4; k++) v4[k] = REGF(NV4097_SET_VIEWPORT_OFFSET + 4 * k);
    glUniform4fv(p->l_offset, 1, v4);
    v4[0] = 2.0f / cur_w; v4[1] = 2.0f / cur_h; v4[2] = v4[3] = 0;
    glUniform4fv(p->l_window, 1, v4);
    if (p->l_branch >= 0) glUniform1ui(p->l_branch, REG(0x1EA4));
    if (p->fp.nconst && p->l_fc >= 0) {
        static float fc[FP_MAX_CONST][4];
        u32 sp = REG(NV4097_SET_SHADER_PROGRAM);
        u32 fea = rsx_ea((sp & 3) - 1, sp & ~3u);
        for (u32 k = 0; k < p->fp.nconst; k++)
            for (int c = 0; c < 4; c++) {
                u32 w = rd32(fea + p->fp.const_off[k] + 4 * c);
                w = (w << 16) | (w >> 16);
                memcpy(&fc[k][c], &w, 4);
            }
        glUniform4fv(p->l_fc, p->fp.nconst, &fc[0][0]);
    }
    float ts[16][4];
    for (u32 u = 0; u < 16; u++) {
        ts[u][0] = ts[u][1] = ts[u][2] = ts[u][3] = 1.0f;
        if (p->fp.tex_mask >> u & 1) bind_texture(u, ts[u]);
    }
    if (listing()) list_inputs(p);
    if (p->l_tex_scale >= 0) glUniform4fv(p->l_tex_scale, 16, &ts[0][0]);
    v4[0] = REG(NV4097_SET_ALPHA_TEST_ENABLE) ? (float)((REG(NV4097_SET_ALPHA_FUNC) & 7) + 1) : 0.0f;
    v4[1] = (REG(NV4097_SET_ALPHA_REF) & 0xFF) / 255.0f;
    v4[2] = v4[3] = 0;
    if (p->l_alpha >= 0) glUniform4fv(p->l_alpha, 1, v4);

    // draw
    GLenum prim = gl_prim(d->prim);
    if (d->indexed || d->prim == 8) {
        u32 n = 0;
        if (!d->indexed) {
            if ((size_t)total * 6 > ebuf_cap) { ebuf_cap = (size_t)total * 6; ebuf = realloc(ebuf, ebuf_cap * 4); }
            for (u32 r = 0; r < d->nranges; r++)
                for (u32 k = 0; k < d->count[r]; k++) ebuf[n++] = d->first[r] + k;
        } else n = total;
        for (u32 k = 0; k < n; k++) if (ebuf[k] != 0xFFFFFFFFu) ebuf[k] -= vmin;
        u32 *el = ebuf, cnt = n;
        if (d->prim == 8) {   // quads -> triangles (in the upper part of the buffer)
            u32 *q = ebuf + n, m = 0;
            for (u32 k = 0; k + 3 < n; k += 4) {
                q[m++] = ebuf[k]; q[m++] = ebuf[k + 1]; q[m++] = ebuf[k + 2];
                q[m++] = ebuf[k + 2]; q[m++] = ebuf[k + 3]; q[m++] = ebuf[k];
            }
            el = q; cnt = m;
        }
        if (restart) glEnable(GL_PRIMITIVE_RESTART_FIXED_INDEX); else glDisable(GL_PRIMITIVE_RESTART_FIXED_INDEX);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ibo);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, (size_t)cnt * 4, el, GL_STREAM_DRAW);
        if (d->prim == 8 || prim == GL_TRIANGLES || prim == GL_LINES || prim == GL_POINTS || d->nranges == 1)
            glDrawElements(prim, cnt, GL_UNSIGNED_INT, 0);
        else {   // strips/fans: one primitive per range
            u32 at = 0;
            for (u32 r = 0; r < d->nranges; r++) { glDrawElements(prim, d->count[r], GL_UNSIGNED_INT, (const void *)((size_t)at * 4)); at += d->count[r]; }
        }
    } else {
        for (u32 r = 0; r < d->nranges; r++) glDrawArrays(prim, d->first[r] - vmin, d->count[r]);
    }
}

void gfx_draw(const RsxDraw *d) { u64 t0 = plat_usec(); draw(d); pt[0] += plat_usec() - t0; pn[0]++; }

// ---------------------------------------------------------------- 2D copies
// color surface that holds the w x h rectangle of an image in video memory; ox/oy = where it starts in the surface
static Surf *surf_find_rect(const RsxImg *i, u32 w, u32 h, u32 *ox, u32 *oy) {
    Surf *best = NULL;
    u32 at = i->off + i->y * i->pitch + i->x * 4;
    if (i->loc || !i->pitch) return NULL;
    for (int k = 0; k < MAX_SURF; k++) {
        Surf *s = &surfs[k];
        if (!s->tex || (s->fmt & 0x100) || at < s->off || (best && best->used > s->used)) continue;
        u32 d = at - s->off, x = d % i->pitch / 4, y = d / i->pitch;
        if (x + w > s->w || y + h > s->h) continue;
        best = s; *ox = x; *oy = y;
    }
    return best;
}

int gfx_on_surface(const RsxImg *i, u32 w, u32 h) { u32 x, y; return surf_find_rect(i, w, h, &x, &y) != NULL; }

// The result always lands in guest memory too: the CPU and SPUs read it back (emblems are compressed there).
static void image_copy(const RsxImg *dst, const RsxImg *src, u32 w, u32 h, u32 bpp, u32 du, u32 dv) {
    static GLuint cfbo;
    static u8 *in, *out;
    static size_t cap;
    u32 sw = (u32)(((u64)(w - 1) * du) >> 20) + 1, sh = (u32)(((u64)(h - 1) * dv) >> 20) + 1, x, y;
    if (w > 4096 || h > 4096 || sw > 4096 || sh > 4096 || !dst->pitch) return;
    size_t need = (size_t)(sw > w ? sw : w) * (sh > h ? sh : h) * 4;
    if (need > cap) { cap = need; in = realloc(in, cap); out = realloc(out, cap); }
    u32 dea = rsx_ea(dst->loc, dst->off) + dst->y * dst->pitch + dst->x * bpp;
    Surf *s = bpp == 4 ? surf_find_rect(src, sw, sh, &x, &y) : NULL;
    static u32 ncp;
    if (ncp++ < 60) LOGI("[gfx] image copy %u:0x%x (%u %u) %ux%u%s -> %u:0x%x (%u %u) %ux%u bpp %u", src->loc, src->off, src->x, src->y, sw, sh,
                         s ? " target" : "", dst->loc, dst->off, dst->x, dst->y, w, h, bpp);
    if (s && !dst->loc && w * h > 512 * 512) {   // large pictures within video memory stay on the GPU: reading them back waits for the whole frame
        u32 dx = 0, dy = 0;
        Surf *d = surf_find_rect(dst, w, h, &dx, &dy);
        if (!d) { d = surf_get(dst->off + dst->y * dst->pitch + dst->x * 4, w, h, 8); d->pitch = dst->pitch; d->mem = surf_mem(d); }
        if (d != s) {
            static GLuint bf[2];
            if (!bf[0]) glGenFramebuffers(2, bf);
            glBindFramebuffer(GL_READ_FRAMEBUFFER, bf[0]);
            glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s->tex, 0);
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, bf[1]);
            glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, d->tex, 0);
            glDisable(GL_SCISSOR_TEST);
            glColorMask(1, 1, 1, 1);
            glBlitFramebuffer(x, y, x + sw, y + sh, dx, dy, dx + w, dy + h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
            d->used = ++use_clock;
            return;
        }
    }
    if (s && s->fmt != 0xB && s->fmt != 0xC && s->fmt != 0xD) {
        if (!cfbo) glGenFramebuffers(1, &cfbo);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, cfbo);
        glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s->tex, 0);
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glReadPixels(x, y, sw, sh, GL_RGBA, GL_UNSIGNED_BYTE, in);
    } else {
        u32 sea = rsx_ea(src->loc, src->off) + src->y * src->pitch + src->x * bpp;
        for (u32 j = 0; j < sh; j++)
            for (u32 i = 0; i < sw; i++) {
                u8 *o = in + (j * sw + i) * 4;
                const u8 *p = G + sea + j * src->pitch + i * bpp;
                if (bpp == 4) { o[0] = p[1]; o[1] = p[2]; o[2] = p[3]; o[3] = p[0]; } else { o[0] = p[0]; o[1] = p[1]; }
            }
    }
    for (u32 j = 0; j < h; j++) {
        const u8 *row = in + (size_t)(((u64)j * dv) >> 20) * sw * 4;
        for (u32 i = 0; i < w; i++) {
            const u8 *p = row + (((u64)i * du) >> 20) * 4;
            u8 *g = G + dea + j * dst->pitch + i * bpp, *o = out + (j * w + i) * 4;
            memcpy(o, p, 4);
            if (bpp == 4) { g[0] = p[3]; g[1] = p[0]; g[2] = p[1]; g[3] = p[2]; } else { g[0] = p[0]; g[1] = p[1]; }
        }
    }
    s = bpp == 4 ? surf_find_rect(dst, w, h, &x, &y) : NULL;
    if (s && s->fmt != 0xB && s->fmt != 0xC && s->fmt != 0xD) {   // keep a render target at the destination in step
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, s->tex);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glTexSubImage2D(GL_TEXTURE_2D, 0, x, y, w, h, GL_RGBA, GL_UNSIGNED_BYTE, out);
    }
    for (int k = 0; k < MAX_SURF; k++) {   // all targets over the destination: the memory changed because of this copy
        Surf *o = &surfs[k];
        u32 a = rsx_ea(o->off >> 31, o->off & 0x7FFFFFFF);
        if (o->tex && !(o->fmt & 0x100) && a < dea + h * dst->pitch && dea < a + o->h * (o->pitch ? o->pitch : o->w * 4)) o->mem = surf_mem(o);
    }
}

void gfx_copy(const RsxImg *dst, const RsxImg *src, u32 w, u32 h, u32 bpp, u32 du, u32 dv) {
    u64 t0 = plat_usec(); image_copy(dst, src, w, h, bpp, du, dv); pt[3] += plat_usec() - t0; pn[3]++;
}

// ---------------------------------------------------------------- present
static void dump_bmp(const char *path, int w, int h, const u8 *rgba) {
    FILE *f = fopen(path, "wb");
    if (!f) return;
    u32 row = w * 3, pad = (4 - row % 4) % 4, size = 54 + (row + pad) * h;
    u8 hd[54] = {'B', 'M'};
    memcpy(hd + 2, &size, 4);
    hd[10] = 54; hd[14] = 40;
    memcpy(hd + 18, &w, 4); memcpy(hd + 22, &h, 4);
    hd[26] = 1; hd[28] = 24;
    fwrite(hd, 1, 54, f);
    u8 *line = malloc(row + pad);
    memset(line, 0, row + pad);
    for (int y = 0; y < h; y++) {   // rgba rows are top-down; BMP rows bottom-up
        const u8 *s = rgba + (size_t)(h - 1 - y) * w * 4;
        for (int x = 0; x < w; x++) { line[3 * x] = s[4 * x + 2]; line[3 * x + 1] = s[4 * x + 1]; line[3 * x + 2] = s[4 * x]; }
        fwrite(line, 1, row + pad, f);
    }
    free(line);
    fclose(f);
}

void gfx_flip(u32 off, u32 pitch, u32 w, u32 h) {
    flips++;
    if (gfx_list) gfx_list = gfx_list == 1 ? 2 : 0;
    if (!w || !h || w > 4096 || h > 4096) { glplat_present(); return; }
    GLuint src = 0;
    Surf *s = surf_find(off, 0, w, h);
    if (s) {
        src = s->tex;
        w = s->w < w ? s->w : w;
        h = s->h < h ? s->h : h;
    } else {   // nothing rendered there: show guest memory (X8R8G8B8, big-endian)
        size_t need = (size_t)w * h * 4;
        if (need > tex_buf_cap) { tex_buf_cap = need; tex_buf = realloc(tex_buf, need); }
        u32 ea = rsx_local_ea(off);
        for (u32 y = 0; y < h; y++)
            for (u32 x = 0; x < w; x++) {
                u32 v = rd32(ea + y * pitch + x * 4);
                u8 *o = tex_buf + (y * w + x) * 4;
                o[0] = (u8)(v >> 16); o[1] = (u8)(v >> 8); o[2] = (u8)v; o[3] = 255;
            }
        glBindTexture(GL_TEXTURE_2D, disp_tex);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, tex_buf);
        src = disp_tex;
    }
    static GLuint rfbo;
    if (!rfbo) glGenFramebuffers(1, &rfbo);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, rfbo);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, src, 0);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
    glDisable(GL_SCISSOR_TEST);
    glColorMask(1, 1, 1, 1);
    int ww, wh;
    glplat_size(&ww, &wh);
    glViewport(0, 0, ww, wh);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    // letterbox to the source aspect, flipping vertically (row 0 = top)
    int dw = ww, dh = (int)((long long)ww * h / w);
    if (dh > wh) { dh = wh; dw = (int)((long long)wh * w / h); }
    int dx = (ww - dw) / 2, dy = (wh - dh) / 2;
    glBlitFramebuffer(0, 0, w, h, dx, dy + dh, dx + dw, dy, GL_COLOR_BUFFER_BIT, GL_LINEAR);
    if (dump_every && flips % dump_every == 0) {
        size_t need = (size_t)w * h * 4;
        u8 *px = malloc(need);
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px);
        char path[96];
        snprintf(path, sizeof path, "run/frames/frame_%05llu.bmp", (unsigned long long)flips);
        dump_bmp(path, w, h, px);
        free(px);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    static int errs;
    for (GLenum er; errs < 40 && (er = glGetError());) { errs++; LOGW("[gfx] GL error 0x%x at flip %llu", er, (unsigned long long)flips); }
    glplat_present();
}

// ---------------------------------------------------------------- init
int gfx_init(void) {
    const char *e = getenv("ACVD_GFX");
    if (e && *e == '0') return -1;
    if (glplat_init(1280, 720)) { LOGW("[gfx] no GL window; rendering disabled"); return -1; }
#define GL_LOAD(ret, name, args) p_##name = (ret(GLAPIENTRY *) args)glplat_proc(#name); \
    if (!p_##name) { LOGW("[gfx] missing GL entry point %s", #name); return -1; }
    GL_FUNCS(GL_LOAD)
#undef GL_LOAD
    p_glClearDepthf = (void(GLAPIENTRY *)(GLfloat))glplat_proc("glClearDepthf");
    LOGW("[gfx] %s / %s / %s", glGetString(GL_VENDOR), glGetString(GL_RENDERER), glGetString(GL_VERSION));
    e = getenv("ACVD_DUMP_FRAMES");
    dump_every = e ? atoi(e) : 0;
    e = getenv("ACVD_LIST_TARGET");
    list_target = e ? strtoul(e, NULL, 0) : 0;
    dump_shaders = getenv("ACVD_DUMP_SHADERS") != NULL;
    if (dump_every) plat_mkdir("run/frames");
    plat_mkdir("run/shaders");
    glGenFramebuffers(1, &fbo);
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    glGenBuffers(1, &vbo);
    glGenBuffers(1, &ibo);
    glGenBuffers(1, &ubo_vc);
    glGenTextures(1, &disp_tex);
    glBindTexture(GL_TEXTURE_2D, disp_tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
    glGenTextures(1, &dummy_tex);
    glBindTexture(GL_TEXTURE_2D, dummy_tex);
    u32 white = 0xFFFFFFFFu;
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, &white);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
    return 0;
}

void gfx_shutdown(void) {}
