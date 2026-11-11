// SPU single-precision "extended range" semantics, shared by the interpreter and recompiled code.
//
// SPU single precision has no infinities or NaNs: exponent 255 is an ordinary binade (values up to
// 2^129 - 2^105), results beyond it saturate to the largest magnitude (0x7FFFFFFF with the sign),
// denormal inputs are zero and tiny results flush to zero, rounding is toward zero. With MXCSR =
// RZ | FTZ | DAZ the host's SSE arithmetic already matches everywhere except where an operand or
// the result has exponent 255; for add / sub / mul / fma that always shows up as a host result
// with exponent 255 (an Inf or NaN input never gives a finite host result, and an overflow gives
// Inf), so the fast path checks only the result and redoes those lanes here in double precision.
// (2026-10-24: game code uses 0x7F800000 = 2^128 as a "large" bound; on the host it became Inf,
// Inf - Inf / 0 * Inf produced NaNs, a level 3 SPU job never converged and the game stalled.)
//
// Compares order the values as sign-magnitude integers (exact for the whole extended range,
// +0 == -0, denormals = 0).
#pragma once
#include "spu.hpp"
#include <immintrin.h>
#include <bit>
#include <cmath>

namespace rfom::spu::xf {

// SPU single -> double, exactly (exponent 255 is a normal binade; exponent 0 is zero).
RFOM_FORCEINLINE f64 get(u32 b) {
    u32 e = (b >> 23) & 0xFF;
    if (e == 0) return (b & 0x80000000u) ? -0.0 : 0.0;
    u64 d = (u64(b & 0x80000000u) << 32) | (u64(e - 127 + 1023) << 52) | (u64(b & 0x7FFFFF) << 29);
    return std::bit_cast<f64>(d);
}

// double -> SPU single: truncation toward zero, saturation, flush to (signed) zero.
RFOM_FORCEINLINE u32 put(f64 v) {
    u64 d = std::bit_cast<u64>(v);
    u32 sign = u32(d >> 32) & 0x80000000u;
    s32 e = s32((d >> 52) & 0x7FF);
    if (e == 0x7FF) return (d & 0xFFFFFFFFFFFFFull) ? 0 : sign | 0x7FFFFFFFu;  // (NaN cannot arise from SPU values)
    s32 se = e - 1023 + 127;
    if (e == 0 || se < 1) return sign;
    if (se > 255) return sign | 0x7FFFFFFFu;
    return sign | (u32(se) << 23) | u32((d >> 29) & 0x7FFFFF);
}

RFOM_FORCEINLINE bool special(u32 b) { return (b & 0x7F800000u) == 0x7F800000u; }

// The SPU-exact operation on one lane (only called when the host result was special). Doubles
// use the current MXCSR (round toward zero in SPU mode); a product of two singles is exact in
// double and rounding toward zero twice equals rounding once.
RFOM_FORCEINLINE f64 fma64(f64 a, f64 b, f64 c) { return _mm_cvtsd_f64(_mm_fmadd_sd(_mm_set_sd(a), _mm_set_sd(b), _mm_set_sd(c))); }
inline u32 add(u32 a, u32 b) { return put(get(a) + get(b)); }
inline u32 sub(u32 a, u32 b) { return put(get(a) - get(b)); }
inline u32 mul(u32 a, u32 b) { return put(get(a) * get(b)); }
inline u32 madd(u32 a, u32 b, u32 c) { return put(fma64(get(a), get(b), get(c))); }
inline u32 msub(u32 a, u32 b, u32 c) { return put(fma64(get(a), get(b), -get(c))); }
inline u32 nmsub(u32 a, u32 b, u32 c) { return put(-fma64(get(a), get(b), -get(c))); }  // c - a*b as -(a*b - c)

// Reciprocal estimates for exponent-255 inputs (the fast path handles the rest).
inline u32 recip(u32 a) { return put(1.0 / get(a)); }
inline u32 rsqrt(u32 a) { return put(1.0 / std::sqrt(std::fabs(get(a)))); }

// Compare keys: signed order of the SPU value.
RFOM_FORCEINLINE s32 key(u32 b) {
    if (!(b & 0x7F800000u)) return 0;
    s32 m = s32(b & 0x7FFFFFFFu);
    return (b & 0x80000000u) ? -m : m;
}
RFOM_FORCEINLINE s32 mkey(u32 b) { return (b & 0x7F800000u) ? s32(b & 0x7FFFFFFFu) : 0; }
RFOM_FORCEINLINE __m128i key4(__m128i x) {
    __m128i mag = _mm_and_si128(x, _mm_set1_epi32(0x7FFFFFFF));
    __m128i zero = _mm_cmpeq_epi32(_mm_and_si128(x, _mm_set1_epi32(0x7F800000)), _mm_setzero_si128());
    mag = _mm_andnot_si128(zero, mag);
    __m128i neg = _mm_srai_epi32(x, 31);
    return _mm_sub_epi32(_mm_xor_si128(mag, neg), neg);
}
RFOM_FORCEINLINE __m128i mkey4(__m128i x) {
    __m128i mag = _mm_and_si128(x, _mm_set1_epi32(0x7FFFFFFF));
    __m128i zero = _mm_cmpeq_epi32(_mm_and_si128(x, _mm_set1_epi32(0x7F800000)), _mm_setzero_si128());
    return _mm_andnot_si128(zero, mag);
}
// Lanes whose host result has exponent 255 (movemask bits).
RFOM_FORCEINLINE int special4(__m128 r) {
    __m128i e = _mm_and_si128(_mm_castps_si128(r), _mm_set1_epi32(0x7F800000));
    return _mm_movemask_ps(_mm_castsi128_ps(_mm_cmpeq_epi32(e, _mm_set1_epi32(0x7F800000))));
}

}  // namespace rfom::spu::xf
