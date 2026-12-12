// Small helpers used by generated code (saturation, float->int conversions).
#pragma once
#include "ppu.h"

static inline u8  sat_u8 (s64 x) { return x < 0 ? 0 : x > 0xFF ? 0xFF : (u8)x; }
static inline u16 sat_u16(s64 x) { return x < 0 ? 0 : x > 0xFFFF ? 0xFFFF : (u16)x; }
static inline u32 sat_u32(s64 x) { return x < 0 ? 0 : x > 0xFFFFFFFFll ? 0xFFFFFFFFu : (u32)x; }
static inline s8  sat_s8 (s64 x) { return x < -128 ? -128 : x > 127 ? 127 : (s8)x; }
static inline s16 sat_s16(s64 x) { return x < -32768 ? -32768 : x > 32767 ? 32767 : (s16)x; }
static inline s32 sat_s32(s64 x) { return x < INT32_MIN ? INT32_MIN : x > INT32_MAX ? INT32_MAX : (s32)x; }

// PPC semantics: NaN -> most negative (fctiw) / 0 (vctsxs), out of range saturates.
static inline s32 cvt_d2s32_sat(double x) {
    if (x != x) return INT32_MIN;
    if (x >= 2147483647.0) return INT32_MAX;
    if (x <= -2147483648.0) return INT32_MIN;
    return (s32)x;
}
static inline s64 cvt_d2s64_sat(double x) {
    if (x != x) return INT64_MIN;
    if (x >= 9223372036854775807.0) return INT64_MAX;
    if (x <= -9223372036854775808.0) return INT64_MIN;
    return (s64)x;
}
static inline s32 cvt_f2s32_sat(float x) {
    if (x != x) return 0;
    if (x >= 2147483647.0f) return INT32_MAX;
    if (x <= -2147483648.0f) return INT32_MIN;
    return (s32)x;
}
static inline u32 cvt_f2u32_sat(float x) {
    if (x != x || x <= 0.0f) return 0;
    if (x >= 4294967295.0f) return 0xFFFFFFFFu;
    return (u32)x;
}
