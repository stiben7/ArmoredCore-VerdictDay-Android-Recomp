// RSX shader microcode -> Vulkan GLSL translators (body only; the backend adds the #version line).
#pragma once
#include "rt.h"
#include <stddef.h>

// Uniforms, set 0: binding 0 = vertex program constants, 1 = values of the draw (fp_alpha x: func, 0 = off, y: ref), 2.. = texture units.
#define RSX_DRAW_BLOCK "layout(std140, set = 0, binding = 1) uniform Draw {\n  vec4 vp_scale; vec4 vp_offset; vec4 vp_window; vec4 fp_alpha; uvec4 vp_branch;\n  vec4 tex_scale[16];\n"
typedef struct { float vp_scale[4], vp_offset[4], vp_window[4], fp_alpha[4]; u32 vp_branch[4]; float tex_scale[16][4]; } RsxDrawBlock;   // + float fc[][4]

// Vertex program: start = TRANSFORM_PROGRAM_START. in_mask: inputs read (bit n = attribute n); ninsn: span.
// Outputs: varyings v1..v15 (= RSX output registers 1..15); position goes through the viewport transform
// (uniforms vp_scale, vp_offset, vp_window = (2/width, 2/height)).
int rsx_vp_translate(const u32 *ucode, u32 start, char *out, size_t cap, u32 *in_mask, u32 *ninsn);

// Fragment program in guest memory at ea (16-byte slots, halfword-swapped words; constants are inline slots).
#define FP_MAX_CONST 1024
typedef struct {
    u32 size;                    // bytes up to and including the end instruction (and its constant)
    u32 nconst;                  // inline constants, uploaded as uniform fc[k] from the slot offsets below
    u32 const_off[FP_MAX_CONST];
    u32 tex_mask;                // texture units sampled
    u64 hash;                    // instruction words only (constants excluded)
} FPInfo;
// tex_dims: 2 bits per unit (1 = 1D, 2 = 2D, 3 = 3D) | cube flags in bits 32+ | depth read as color in bits 48+ ; un_mask: unnormalized units
int rsx_split_regs(char *src, size_t cap);   // after both translators
int rsx_fp_scan(u32 ea, FPInfo *info);
int rsx_fp_translate(u32 ea, u32 ctrl, u64 tex_dims, char *out, size_t cap, FPInfo *info);
