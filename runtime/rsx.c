// RSX state tracker: register file, vertex program/constant upload, draw batching. See rsx.h.
#include "rsx.h"
#include <stdlib.h>
#include <string.h>

u32 rsx_reg[0x10000 / 4];
u32 rsx_vp_ucode[512 * 4];
float rsx_vp_const[512][4];
u32 rsx_vp_ucode_gen;
u32 rsx_vp_const_gen;

static u32 vp_cursor;      // word index for the next TRANSFORM_PROGRAM word
static u32 const_cursor;   // float index for the next TRANSFORM_CONSTANT word
static RsxDraw cur;        // draw being collected between BEGIN and END
static int in_begin;
static u32 *inline_buf;
static u32 inline_cap;
static int gfx_on = -1;
void rsx_sync(void) { if (gfx_on > 0) gfx_sync(); }
static u64 n_draws, n_clears;

extern u32 gcm_io_ea(void);
u32 rsx_local_ea(u32 offset) { return AREA_RSX_BASE + offset; }
u32 rsx_ea(u32 location, u32 offset) { return location ? gcm_io_ea() + offset : AREA_RSX_BASE + offset; }

static u32 zpass_draws;

static void add_range(u32 a) {
    u32 first = a & 0xFFFFFF, count = (a >> 24) + 1;
    if (cur.nranges && cur.first[cur.nranges - 1] + cur.count[cur.nranges - 1] == first) {   // merge contiguous
        cur.count[cur.nranges - 1] += count;
        return;
    }
    if (cur.nranges == RSX_MAX_RANGES) {   // flush and keep going with the same state
        if (gfx_on > 0) gfx_draw(&cur);
        cur.nranges = 0;
    }
    cur.first[cur.nranges] = first;
    cur.count[cur.nranges] = count;
    cur.nranges++;
}

// ---------------------------------------------------------------- 2D engine
// NV3062 surface2d (0x6000), NV308A image from command buffer (0xA000), NV3089 scaled image (0xC000)
static u32 dma_loc(u32 dma) { return dma & 1; }   // 0xFEED0000 video memory, 0xFEED0001 main memory

// cellGcmSetInlineTransfer: the engine uses it to patch fragment program constants
static void inline_word(u32 i, u32 v) {
    u32 fmt = rsx_reg[0x6300 >> 2], pt = rsx_reg[0xA304 >> 2], sz = rsx_reg[0xA308 >> 2];
    u32 w = sz & 0xFFFF, h = sz >> 16;
    static int warned;
    if (fmt != 0xA && fmt != 0xB) { if (!warned++) LOGW("[rsx] inline transfer format 0x%x not supported", fmt); return; }
    if (!w || i >= w * h) return;
    u32 x = (pt & 0xFFFF) + i % w, y = (pt >> 16) + i / w;
    wr32(rsx_ea(dma_loc(rsx_reg[0x6188 >> 2]), rsx_reg[0x630C >> 2]) + y * (rsx_reg[0x6304 >> 2] >> 16) + x * 4, v);
}

static void scaled_image(void) {
    u32 sfmt = rsx_reg[0xC300 >> 2], dfmt = rsx_reg[0x6300 >> 2];
    u32 clip_pt = rsx_reg[0xC308 >> 2], clip_sz = rsx_reg[0xC30C >> 2], out_pt = rsx_reg[0xC310 >> 2], out_sz = rsx_reg[0xC314 >> 2];
    u32 du = rsx_reg[0xC318 >> 2], dv = rsx_reg[0xC31C >> 2], in_pt = rsx_reg[0xC40C >> 2];
    static int warned;
    u32 bpp = (sfmt == 3 || sfmt == 4) && dfmt == 0xA ? 4 : sfmt == 7 && dfmt == 4 ? 2 : 0;
    if (!bpp || (rsx_reg[0xC198 >> 2] != 0x313371C3 && rsx_reg[0xC198 >> 2])) {
        if (!warned++) LOGW("[rsx] image copy not supported: formats 0x%x -> 0x%x, surface 0x%x", sfmt, dfmt, rsx_reg[0xC198 >> 2]);
        return;
    }
    // destination = out rectangle cut by the clip rectangle
    s32 ox = (s16)out_pt, oy = (s16)(out_pt >> 16), cx = (s16)clip_pt, cy = (s16)(clip_pt >> 16);
    s32 x0 = ox > cx ? ox : cx, y0 = oy > cy ? oy : cy;
    s32 x1 = ox + (s32)(out_sz & 0xFFFF), y1 = oy + (s32)(out_sz >> 16);
    if (x1 > cx + (s32)(clip_sz & 0xFFFF)) x1 = cx + (s32)(clip_sz & 0xFFFF);
    if (y1 > cy + (s32)(clip_sz >> 16)) y1 = cy + (s32)(clip_sz >> 16);
    if (x1 <= x0 || y1 <= y0) return;
    RsxImg d = {dma_loc(rsx_reg[0x6188 >> 2]), rsx_reg[0x630C >> 2], rsx_reg[0x6304 >> 2] >> 16, x0, y0};
    RsxImg s = {dma_loc(rsx_reg[0xC184 >> 2]), rsx_reg[0xC408 >> 2], rsx_reg[0xC404 >> 2] & 0xFFFF,
                ((in_pt & 0xFFFF) >> 4) + (u32)(((u64)(x0 - ox) * du) >> 20), ((in_pt >> 16) >> 4) + (u32)(((u64)(y0 - oy) * dv) >> 20)};
    if (gfx_on > 0) gfx_copy(&d, &s, x1 - x0, y1 - y0, bpp, du, dv);
}

// NV0039 memory to memory copy (0x2000): rows of bytes, e.g. a finished render target from video to main memory
static void memory_copy(void) {
    u32 iloc = dma_loc(rsx_reg[0x2184 >> 2]), oloc = dma_loc(rsx_reg[0x2188 >> 2]), ioff = rsx_reg[0x230C >> 2], ooff = rsx_reg[0x2310 >> 2];
    s32 ip = (s32)rsx_reg[0x2314 >> 2], op = (s32)rsx_reg[0x2318 >> 2];
    u32 len = rsx_reg[0x231C >> 2], rows = rsx_reg[0x2320 >> 2], fmt = rsx_reg[0x2324 >> 2], is = fmt & 0xFF, os = (fmt >> 8) & 0xFF;
    static int logged;
    if (logged++ < 12) LOGI("[rsx] memory copy %u:0x%x pitch %d -> %u:0x%x pitch %d, %u bytes x %u, format 0x%x", iloc, ioff, ip, oloc, ooff, op, len, rows, fmt);
    if (is <= 1 && os <= 1) {
        RsxImg s = {iloc, ioff, (u32)ip, 0, 0}, d = {oloc, ooff, (u32)op, 0, 0};
        if (rows == 1) s.pitch = d.pitch = len;
        if (gfx_on > 0 && !(len & 3) && s.pitch >= len && d.pitch >= len && (gfx_on_surface(&s, len / 4, rows) || gfx_on_surface(&d, len / 4, rows))) {
            gfx_copy(&d, &s, len / 4, rows, 4, 1 << 20, 1 << 20);
            return;
        }
    }
    u32 in = rsx_ea(iloc, ioff), out = rsx_ea(oloc, ooff);
    for (u32 y = 0; y < rows; y++, in += ip, out += op) {
        if (is <= 1 && os <= 1) memmove(G + out, G + in, len);
        else for (u32 x = 0; x < len; x++) G[out + x * os] = G[in + x * is];
    }
}

// one method write; called by the FIFO thread for every data word of every packet
void rsx_method(u32 m, u32 a) {
    if (gfx_on < 0) gfx_on = gfx_init() == 0;
    if (m < 0x10000) rsx_reg[m >> 2] = a;

    if (m == 0x2328) { memory_copy(); return; }   // BUFFER_NOTIFY starts the copy
    if (m >= NV4097_SET_TRANSFORM_PROGRAM && m < NV4097_SET_TRANSFORM_PROGRAM + 0x80) {
        rsx_vp_ucode[vp_cursor++ & (512 * 4 - 1)] = a;
        rsx_vp_ucode_gen++;
        return;
    }
    if (m >= NV4097_SET_TRANSFORM_CONSTANT && m < NV4097_SET_TRANSFORM_CONSTANT + 0x80) {
        u32 i = const_cursor++ & (512 * 4 - 1);
        memcpy(&rsx_vp_const[i >> 2][i & 3], &a, 4);
        rsx_vp_const_gen++;
        return;
    }
    switch (m) {
    // Occlusion tests. The answer is always "visible": waiting for the GPU would stall it, and an object the game takes for
    // hidden is not drawn at all. 0x17C8 clears the counter, 0x1800 stores {time, pixels, 0} as report number offset / 16.
    case 0x17C8: zpass_draws = 0; break;
    case 0x1800: {
        extern u32 gcm_report_ea(u32 dma, u32 offset);
        u32 ea = gcm_report_ea(RSX_REG(0x01A8), a & 0xFFFFFF), type = a >> 24;
        if (!ea) break;
        wr64(ea, plat_usec() * 1000);
        wr32(ea + 8, type == 1 ? (zpass_draws ? 0x8000 : 0) : 0);
        wr32(ea + 12, 0);
        break;
    }
    case NV4097_SET_TRANSFORM_PROGRAM_LOAD: vp_cursor = a * 4; break;
    case NV4097_SET_TRANSFORM_CONSTANT_LOAD: const_cursor = a * 4; break;
    case NV4097_SET_BEGIN_END:
        if (a) {
            memset(&cur, 0, sizeof cur);
            cur.prim = a;
            in_begin = 1;
        } else if (in_begin) {
            in_begin = 0;
            if (cur.indexed == 2) {
                cur.inline_data = inline_buf;
                if (cur.inline_words) cur.nranges = 1;
            } else if (cur.indexed == 1) {
                u32 dma = RSX_REG(NV4097_SET_INDEX_ARRAY_DMA);
                cur.index_ea = rsx_ea(dma & 0xF, RSX_REG(NV4097_SET_INDEX_ARRAY_ADDRESS));
                cur.index_type = (dma >> 4) & 0xF;
            }
            if (cur.nranges) {
                n_draws++;
                zpass_draws++;
                if (gfx_on > 0) gfx_draw(&cur);
            }
        }
        break;
    case NV4097_DRAW_ARRAYS: cur.indexed = 0; add_range(a); break;
    case NV4097_DRAW_INDEX_ARRAY: cur.indexed = 1; add_range(a); break;
    case NV4097_INLINE_ARRAY:
        cur.indexed = 2;
        if (cur.inline_words == inline_cap) {
            inline_cap = inline_cap ? inline_cap * 2 : 4096;
            inline_buf = realloc(inline_buf, inline_cap * 4);
        }
        inline_buf[cur.inline_words++] = a;
        break;
    case NV4097_CLEAR_SURFACE:
        n_clears++;
        if (gfx_on > 0) gfx_clear(a);
        break;
    case 0xC40C: scaled_image(); break;   // IN: last word of the packet starts the copy
    default:
        if (m >= 0xA400 && m < 0xC000) inline_word((m - 0xA400) >> 2, a);
        break;
    }
}

void rsx_flip(u32 id) {
    if (gfx_on < 0) gfx_on = gfx_init() == 0;
    extern u32 gcm_display_info(u32 id, u32 *pitch, u32 *w, u32 *h);
    u32 pitch, w, h, off = gcm_display_info(id, &pitch, &w, &h);
    static int stats = -1;
    static u64 frames;
    if (stats < 0) stats = getenv("ACVD_RSX_STATS") != NULL;
    frames++;
    if (stats && frames % 60 == 0) {
        LOGW("[rsx] frame %llu: %llu draws, %llu clears since last report", (unsigned long long)frames,
             (unsigned long long)n_draws, (unsigned long long)n_clears);
        n_draws = n_clears = 0;
    }
    if (gfx_on > 0) gfx_flip(off, pitch, w, h);
}
