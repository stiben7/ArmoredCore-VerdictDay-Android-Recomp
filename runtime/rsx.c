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
static u64 n_draws, n_clears;

extern u32 gcm_io_ea(void);
u32 rsx_local_ea(u32 offset) { return AREA_RSX_BASE + offset; }
u32 rsx_ea(u32 location, u32 offset) { return location ? gcm_io_ea() + offset : AREA_RSX_BASE + offset; }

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

// one method write; called by the FIFO thread for every data word of every packet
void rsx_method(u32 m, u32 a) {
    if (gfx_on < 0) gfx_on = gfx_init() == 0;
    if (m < 0x10000) rsx_reg[m >> 2] = a;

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
    default: break;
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
