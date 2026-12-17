// RSX (NV47 / "Curie") state tracker shared by the FIFO thread and the graphics backend.
// The FIFO thread (rsx.c) writes every method into a register file, keeps the uploaded vertex program and its
// constants, and turns BEGIN_END / DRAW_* / CLEAR_SURFACE / flips into backend calls (gfx.h).
#pragma once
#include "rt.h"

#define RSX_REG(m) rsx_reg[(m) >> 2]
extern u32 rsx_reg[0x10000 / 4];

// vertex program store: 512 instructions x 4 words, constants 468 x vec4 (as raw floats)
extern u32 rsx_vp_ucode[512 * 4];
extern float rsx_vp_const[512][4];
extern u32 rsx_vp_ucode_gen;
extern u32 rsx_vp_const_gen;      // bumped on every constant upload      // bumped on every program upload, to invalidate cached translations

// a draw: one BEGIN_END pair, possibly many DRAW_ARRAYS / DRAW_INDEX_ARRAY ranges (all the same kind)
#define RSX_MAX_RANGES 256
typedef struct {
    u32 prim;                    // CELL_GCM_PRIMITIVE_* (1 points .. 10 polygon)
    int indexed;                 // 0: arrays, 1: index array, 2: inline array
    u32 nranges;
    u32 first[RSX_MAX_RANGES], count[RSX_MAX_RANGES];
    u32 index_ea, index_type;    // index_type 0 = u32, 1 = u16
    const u32 *inline_data;      // INLINE_ARRAY words (big-endian, as written to the FIFO)
    u32 inline_words;
} RsxDraw;

// guest effective address of an RSX offset in a DMA location (0 = local memory, 1 = main/IO)
u32 rsx_ea(u32 location, u32 offset);
u32 rsx_local_ea(u32 offset);

// method ids used by more than one file
enum {
    NV4097_SET_SURFACE_CLIP_HORIZONTAL = 0x0200, NV4097_SET_SURFACE_CLIP_VERTICAL = 0x0204,
    NV4097_SET_SURFACE_FORMAT = 0x0208, NV4097_SET_SURFACE_PITCH_A = 0x020C, NV4097_SET_SURFACE_COLOR_AOFFSET = 0x0210,
    NV4097_SET_SURFACE_ZETA_OFFSET = 0x0214, NV4097_SET_SURFACE_COLOR_BOFFSET = 0x0218, NV4097_SET_SURFACE_PITCH_B = 0x021C,
    NV4097_SET_SURFACE_COLOR_TARGET = 0x0220, NV4097_SET_SURFACE_PITCH_Z = 0x022C,
    NV4097_SET_SURFACE_PITCH_C = 0x0280, NV4097_SET_SURFACE_PITCH_D = 0x0284,
    NV4097_SET_SURFACE_COLOR_COFFSET = 0x0288, NV4097_SET_SURFACE_COLOR_DOFFSET = 0x028C,
    NV4097_SET_CONTEXT_DMA_COLOR_A = 0x0194, NV4097_SET_CONTEXT_DMA_COLOR_B = 0x018C, NV4097_SET_CONTEXT_DMA_ZETA = 0x0198,
    NV4097_SET_CONTEXT_DMA_COLOR_C = 0x01B4, NV4097_SET_CONTEXT_DMA_COLOR_D = 0x01B8,
    NV4097_SET_WINDOW_OFFSET = 0x02B8,
    NV4097_SET_ALPHA_TEST_ENABLE = 0x0304, NV4097_SET_ALPHA_FUNC = 0x0308, NV4097_SET_ALPHA_REF = 0x030C,
    NV4097_SET_BLEND_ENABLE = 0x0310, NV4097_SET_BLEND_FUNC_SFACTOR = 0x0314, NV4097_SET_BLEND_FUNC_DFACTOR = 0x0318,
    NV4097_SET_BLEND_COLOR = 0x031C, NV4097_SET_BLEND_EQUATION = 0x0320, NV4097_SET_COLOR_MASK = 0x0324,
    NV4097_SET_STENCIL_TEST_ENABLE = 0x0328, NV4097_SET_STENCIL_MASK = 0x032C, NV4097_SET_STENCIL_FUNC = 0x0330,
    NV4097_SET_STENCIL_FUNC_REF = 0x0334, NV4097_SET_STENCIL_FUNC_MASK = 0x0338, NV4097_SET_STENCIL_OP_FAIL = 0x033C,
    NV4097_SET_STENCIL_OP_ZFAIL = 0x0340, NV4097_SET_STENCIL_OP_ZPASS = 0x0344,
    NV4097_SET_SHADE_MODE = 0x0368, NV4097_SET_LOGIC_OP_ENABLE = 0x0374,
    NV4097_SET_CLIP_MIN = 0x0394, NV4097_SET_CLIP_MAX = 0x0398,
    NV4097_SET_SCISSOR_HORIZONTAL = 0x08C0, NV4097_SET_SCISSOR_VERTICAL = 0x08C4,
    NV4097_SET_SHADER_PROGRAM = 0x08E4,
    NV4097_SET_VIEWPORT_HORIZONTAL = 0x0A00, NV4097_SET_VIEWPORT_VERTICAL = 0x0A04,
    NV4097_SET_VIEWPORT_OFFSET = 0x0A20, NV4097_SET_VIEWPORT_SCALE = 0x0A30,
    NV4097_SET_DEPTH_FUNC = 0x0A6C, NV4097_SET_DEPTH_MASK = 0x0A70, NV4097_SET_DEPTH_TEST_ENABLE = 0x0A74,
    NV4097_SET_TEX_COORD_CONTROL = 0x0B40,
    NV4097_SET_TRANSFORM_PROGRAM = 0x0B80,
    NV4097_SET_VERTEX_DATA_ARRAY_OFFSET = 0x1680, NV4097_SET_VERTEX_DATA_ARRAY_FORMAT = 0x1740,
    NV4097_SET_FRONT_FACE = 0x1834, NV4097_SET_CULL_FACE_ENABLE = 0x183C, NV4097_SET_CULL_FACE = 0x1830,
    NV4097_SET_BEGIN_END = 0x1808, NV4097_DRAW_ARRAYS = 0x1814, NV4097_INLINE_ARRAY = 0x1818,
    NV4097_SET_INDEX_ARRAY_ADDRESS = 0x181C, NV4097_SET_INDEX_ARRAY_DMA = 0x1820, NV4097_DRAW_INDEX_ARRAY = 0x1824,
    NV4097_SET_TEXTURE_OFFSET = 0x1A00, NV4097_SET_TEXTURE_FORMAT = 0x1A04, NV4097_SET_TEXTURE_ADDRESS = 0x1A08,
    NV4097_SET_TEXTURE_CONTROL0 = 0x1A0C, NV4097_SET_TEXTURE_CONTROL1 = 0x1A10, NV4097_SET_TEXTURE_FILTER = 0x1A14,
    NV4097_SET_TEXTURE_IMAGE_RECT = 0x1A18, NV4097_SET_TEXTURE_BORDER_COLOR = 0x1A1C,
    NV4097_SET_TEXTURE_CONTROL3 = 0x1840,
    NV4097_SET_SHADER_CONTROL = 0x1D60, NV4097_SET_SHADER_WINDOW = 0x1D88,
    NV4097_SET_ZSTENCIL_CLEAR_VALUE = 0x1D8C, NV4097_SET_COLOR_CLEAR_VALUE = 0x1D90, NV4097_CLEAR_SURFACE = 0x1D94,
    NV4097_SET_VERTEX_DATA4F_M = 0x1C00,
    NV4097_SET_TRANSFORM_PROGRAM_LOAD = 0x1E9C, NV4097_SET_TRANSFORM_PROGRAM_START = 0x1EA0,
    NV4097_SET_TRANSFORM_CONSTANT_LOAD = 0x1EFC, NV4097_SET_TRANSFORM_CONSTANT = 0x1F00,
    NV4097_SET_VERTEX_ATTRIB_INPUT_MASK = 0x1FF0, NV4097_SET_VERTEX_ATTRIB_OUTPUT_MASK = 0x1FF4,
};

// ---------------------------------------------------------------- backend interface (gfx_*.c)
// All calls are made on the RSX thread. A backend that has no window (null) ignores them.
int  gfx_init(void);                                   // 0 = ok, the backend is active
// 2D engine copy (bpp 2 or 4; du/dv = source step per destination pixel, 12.20 fixed). ea = guest address, loc 0 = video memory.
typedef struct { u32 loc, off, pitch, x, y; } RsxImg;
int  gfx_on_surface(const RsxImg *i, u32 w, u32 h);       // is this part of a render target?
void gfx_copy(const RsxImg *dst, const RsxImg *src, u32 w, u32 h, u32 bpp, u32 du, u32 dv);
void gfx_clear(u32 mask);                              // CLEAR_SURFACE argument
void rsx_sync(void);
void gfx_sync(void);                                  // before a label or reference is written: pictures the CPU may read
void gfx_draw(const RsxDraw *d);
void gfx_flip(u32 buffer_offset, u32 pitch, u32 width, u32 height);   // display buffer in local memory
void gfx_shutdown(void);
