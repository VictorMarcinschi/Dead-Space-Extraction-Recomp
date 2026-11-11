// VMX / AltiVec helpers for recompiled PPU code.
// See v128 in ppu.hpp for the storage convention (byte-reversed register image).
#pragma once
#include "ppu.hpp"
#include <algorithm>
#include <bit>
#include <cmath>
#include <immintrin.h>

namespace rfom::vmx {

#define RFOM_V_LOOP(n) for (int i = 0; i < (n); i++)

template <class T> RFOM_FORCEINLINE T clampv(s64 v, u8& sat) {
    constexpr s64 lo = static_cast<s64>(std::numeric_limits<T>::min());
    constexpr s64 hi = static_cast<s64>(std::numeric_limits<T>::max());
    if (v < lo) { sat = 1; return static_cast<T>(lo); }
    if (v > hi) { sat = 1; return static_cast<T>(hi); }
    return static_cast<T>(v);
}

// --- loads / stores --------------------------------------------------------
// lvx / stvx are one aligned 16-byte SSE access each (a byte loop would let the compiler split
// them): a PPU stvx of a command descriptor must land whole, as it does on the hardware, or an
// SPU's 16-byte DMA get (one aligned load too) can read it half written (R2's raw SPU 1 jumped
// through a zero dispatch entry after 20 minutes of play, 2026-10-26).
RFOM_FORCEINLINE __m128i v_reverse_bytes(__m128i x) {
    const __m128i rev = _mm_set_epi8(0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15);
    return _mm_shuffle_epi8(x, rev);
}
RFOM_FORCEINLINE v128 lvx(u8* base, u64 ea) {
    const u8* p = gptr(base, ea & ~15ull);
    v128 r;
    _mm_store_si128(reinterpret_cast<__m128i*>(&r), v_reverse_bytes(_mm_load_si128(reinterpret_cast<const __m128i*>(p))));
    return r;
}
RFOM_FORCEINLINE void stvx(u8* base, u64 ea, const v128& v) {
    u8* p = gptr(base, ea & ~15ull);
    _mm_store_si128(reinterpret_cast<__m128i*>(p), v_reverse_bytes(_mm_load_si128(reinterpret_cast<const __m128i*>(&v))));
}
RFOM_FORCEINLINE v128 lvlx(u8* base, u64 ea) {
    v128 r{}; u32 a = u32(ea); u32 n = 16 - (a & 15);
    for (u32 i = 0; i < n; i++) r.lb(i) = base[a + i];
    return r;
}
RFOM_FORCEINLINE v128 lvrx(u8* base, u64 ea) {
    v128 r{}; u32 a = u32(ea); u32 k = a & 15;
    for (u32 i = 0; i < k; i++) r.lb(16 - k + i) = base[a - k + i];
    return r;
}
RFOM_FORCEINLINE void stvlx(u8* base, u64 ea, const v128& v) {
    u32 a = u32(ea); u32 n = 16 - (a & 15);
    for (u32 i = 0; i < n; i++) base[a + i] = v.lb(i);
}
RFOM_FORCEINLINE void stvrx(u8* base, u64 ea, const v128& v) {
    u32 a = u32(ea); u32 k = a & 15;
    for (u32 i = 0; i < k; i++) base[a - k + i] = v.lb(16 - k + i);
}
RFOM_FORCEINLINE void stvebx(u8* base, u64 ea, const v128& v) { st8(base, ea, v.lb(u32(ea) & 15)); }
RFOM_FORCEINLINE void stvehx(u8* base, u64 ea, const v128& v) { ea &= ~1ull; st16(base, ea, v.lh((u32(ea) & 15) >> 1)); }
RFOM_FORCEINLINE void stvewx(u8* base, u64 ea, const v128& v) { ea &= ~3ull; st32(base, ea, v.lw((u32(ea) & 15) >> 2)); }
RFOM_FORCEINLINE v128 lvsl(u64 ea) { v128 r; u32 sh = u32(ea) & 15; for (u32 i = 0; i < 16; i++) r.lb(i) = u8(sh + i); return r; }
RFOM_FORCEINLINE v128 lvsr(u64 ea) { v128 r; u32 sh = u32(ea) & 15; for (u32 i = 0; i < 16; i++) r.lb(i) = u8(16 - sh + i); return r; }

// --- logical ---------------------------------------------------------------
RFOM_FORCEINLINE v128 vand(const v128& a, const v128& b) { v128 r; r.d[0] = a.d[0] & b.d[0]; r.d[1] = a.d[1] & b.d[1]; return r; }
RFOM_FORCEINLINE v128 vandc(const v128& a, const v128& b) { v128 r; r.d[0] = a.d[0] & ~b.d[0]; r.d[1] = a.d[1] & ~b.d[1]; return r; }
RFOM_FORCEINLINE v128 vor(const v128& a, const v128& b) { v128 r; r.d[0] = a.d[0] | b.d[0]; r.d[1] = a.d[1] | b.d[1]; return r; }
RFOM_FORCEINLINE v128 vnor(const v128& a, const v128& b) { v128 r; r.d[0] = ~(a.d[0] | b.d[0]); r.d[1] = ~(a.d[1] | b.d[1]); return r; }
RFOM_FORCEINLINE v128 vxor(const v128& a, const v128& b) { v128 r; r.d[0] = a.d[0] ^ b.d[0]; r.d[1] = a.d[1] ^ b.d[1]; return r; }
RFOM_FORCEINLINE v128 vsel(const v128& a, const v128& b, const v128& c) {
    v128 r; r.d[0] = (a.d[0] & ~c.d[0]) | (b.d[0] & c.d[0]); r.d[1] = (a.d[1] & ~c.d[1]) | (b.d[1] & c.d[1]); return r;
}

// --- permutes --------------------------------------------------------------
RFOM_FORCEINLINE v128 vperm(const v128& a, const v128& b, const v128& c) {
    v128 r;
    for (int i = 0; i < 16; i++) { u32 x = c.lb(i) & 31; r.lb(i) = x < 16 ? a.lb(x) : b.lb(x - 16); }
    return r;
}
RFOM_FORCEINLINE v128 vsldoi(const v128& a, const v128& b, u32 sh) {
    v128 r;
    for (u32 i = 0; i < 16; i++) { u32 x = i + sh; r.lb(i) = x < 16 ? a.lb(x) : b.lb(x - 16); }
    return r;
}
// Whole-register shifts. Because storage is byte-reversed, d[1]:d[0] is the
// big-endian 128-bit value as a native integer.
RFOM_FORCEINLINE v128 shl128(const v128& a, u32 n) {
    v128 r; if (n == 0) return a;
    if (n >= 128) { r.d[0] = r.d[1] = 0; return r; }
    if (n >= 64) { r.d[1] = a.d[0] << (n - 64); r.d[0] = 0; return r; }
    r.d[1] = (a.d[1] << n) | (a.d[0] >> (64 - n)); r.d[0] = a.d[0] << n; return r;
}
RFOM_FORCEINLINE v128 shr128(const v128& a, u32 n) {
    v128 r; if (n == 0) return a;
    if (n >= 128) { r.d[0] = r.d[1] = 0; return r; }
    if (n >= 64) { r.d[0] = a.d[1] >> (n - 64); r.d[1] = 0; return r; }
    r.d[0] = (a.d[0] >> n) | (a.d[1] << (64 - n)); r.d[1] = a.d[1] >> n; return r;
}
RFOM_FORCEINLINE v128 vsl(const v128& a, const v128& b) { return shl128(a, b.lb(15) & 7); }
RFOM_FORCEINLINE v128 vsr(const v128& a, const v128& b) { return shr128(a, b.lb(15) & 7); }
RFOM_FORCEINLINE v128 vslo(const v128& a, const v128& b) { return shl128(a, ((b.lb(15) >> 3) & 15) * 8); }
RFOM_FORCEINLINE v128 vsro(const v128& a, const v128& b) { return shr128(a, ((b.lb(15) >> 3) & 15) * 8); }

#define RFOM_MERGE(name, get, n, off)                                            \
    RFOM_FORCEINLINE v128 name(const v128& a, const v128& b) {                  \
        v128 r;                                                                  \
        for (int i = 0; i < n / 2; i++) {                                        \
            r.get(2 * i) = a.get(off + i);                                       \
            r.get(2 * i + 1) = b.get(off + i);                                   \
        }                                                                        \
        return r;                                                                \
    }
RFOM_MERGE(vmrghb, lb, 16, 0)
RFOM_MERGE(vmrglb, lb, 16, 8)
RFOM_MERGE(vmrghh, lh, 8, 0)
RFOM_MERGE(vmrglh, lh, 8, 4)
RFOM_MERGE(vmrghw, lw, 4, 0)
RFOM_MERGE(vmrglw, lw, 4, 2)
#undef RFOM_MERGE

RFOM_FORCEINLINE v128 vspltb(const v128& b, u32 i) { v128 r; u8 x = b.lb(i & 15); RFOM_V_LOOP(16) r.b[i] = x; return r; }
RFOM_FORCEINLINE v128 vsplth(const v128& b, u32 i) { v128 r; u16 x = b.lh(i & 7); RFOM_V_LOOP(8) r.h[i] = x; return r; }
RFOM_FORCEINLINE v128 vspltw(const v128& b, u32 i) { v128 r; u32 x = b.lw(i & 3); RFOM_V_LOOP(4) r.w[i] = x; return r; }
RFOM_FORCEINLINE v128 vspltisb(s32 s) { v128 r; RFOM_V_LOOP(16) r.sb[i] = s8(s); return r; }
RFOM_FORCEINLINE v128 vspltish(s32 s) { v128 r; RFOM_V_LOOP(8) r.sh[i] = s16(s); return r; }
RFOM_FORCEINLINE v128 vspltisw(s32 s) { v128 r; RFOM_V_LOOP(4) r.sw[i] = s; return r; }

// --- pack / unpack ---------------------------------------------------------
RFOM_FORCEINLINE v128 vpkuhum(const v128& a, const v128& b) { v128 r; for (int i = 0; i < 8; i++) { r.lb(i) = u8(a.lh(i)); r.lb(8 + i) = u8(b.lh(i)); } return r; }
RFOM_FORCEINLINE v128 vpkuwum(const v128& a, const v128& b) { v128 r; for (int i = 0; i < 4; i++) { r.lh(i) = u16(a.lw(i)); r.lh(4 + i) = u16(b.lw(i)); } return r; }
RFOM_FORCEINLINE v128 vpkuhus(const v128& a, const v128& b, u8& sat) { v128 r; for (int i = 0; i < 8; i++) { r.lb(i) = clampv<u8>(a.lh(i), sat); r.lb(8 + i) = clampv<u8>(b.lh(i), sat); } return r; }
RFOM_FORCEINLINE v128 vpkuwus(const v128& a, const v128& b, u8& sat) { v128 r; for (int i = 0; i < 4; i++) { r.lh(i) = clampv<u16>(a.lw(i), sat); r.lh(4 + i) = clampv<u16>(b.lw(i), sat); } return r; }
RFOM_FORCEINLINE v128 vpkshss(const v128& a, const v128& b, u8& sat) { v128 r; for (int i = 0; i < 8; i++) { r.lsb(i) = clampv<s8>(a.lsh(i), sat); r.lsb(8 + i) = clampv<s8>(b.lsh(i), sat); } return r; }
RFOM_FORCEINLINE v128 vpkshus(const v128& a, const v128& b, u8& sat) { v128 r; for (int i = 0; i < 8; i++) { r.lb(i) = clampv<u8>(a.lsh(i), sat); r.lb(8 + i) = clampv<u8>(b.lsh(i), sat); } return r; }
RFOM_FORCEINLINE v128 vpkswss(const v128& a, const v128& b, u8& sat) { v128 r; for (int i = 0; i < 4; i++) { r.lsh(i) = clampv<s16>(a.lsw(i), sat); r.lsh(4 + i) = clampv<s16>(b.lsw(i), sat); } return r; }
RFOM_FORCEINLINE v128 vpkswus(const v128& a, const v128& b, u8& sat) { v128 r; for (int i = 0; i < 4; i++) { r.lh(i) = clampv<u16>(a.lsw(i), sat); r.lh(4 + i) = clampv<u16>(b.lsw(i), sat); } return r; }
RFOM_FORCEINLINE u16 pack_px(u32 w) { return u16(((w >> 9) & 0x8000) | ((w >> 9) & 0x7C00) | ((w >> 6) & 0x03E0) | ((w >> 3) & 0x001F)); }
RFOM_FORCEINLINE v128 vpkpx(const v128& a, const v128& b) { v128 r; for (int i = 0; i < 4; i++) { r.lh(i) = pack_px(a.lw(i)); r.lh(4 + i) = pack_px(b.lw(i)); } return r; }
RFOM_FORCEINLINE v128 vupkhsb(const v128& a) { v128 r; for (int i = 0; i < 8; i++) r.lsh(i) = a.lsb(i); return r; }
RFOM_FORCEINLINE v128 vupklsb(const v128& a) { v128 r; for (int i = 0; i < 8; i++) r.lsh(i) = a.lsb(8 + i); return r; }
RFOM_FORCEINLINE v128 vupkhsh(const v128& a) { v128 r; for (int i = 0; i < 4; i++) r.lsw(i) = a.lsh(i); return r; }
RFOM_FORCEINLINE v128 vupklsh(const v128& a) { v128 r; for (int i = 0; i < 4; i++) r.lsw(i) = a.lsh(4 + i); return r; }
RFOM_FORCEINLINE u32 unpack_px(u16 p) {
    return ((p & 0x8000) ? 0xFF000000u : 0u) | (u32((p >> 10) & 31) << 16) | (u32((p >> 5) & 31) << 8) | u32(p & 31);
}
RFOM_FORCEINLINE v128 vupkhpx(const v128& a) { v128 r; for (int i = 0; i < 4; i++) r.lw(i) = unpack_px(a.lh(i)); return r; }
RFOM_FORCEINLINE v128 vupklpx(const v128& a) { v128 r; for (int i = 0; i < 4; i++) r.lw(i) = unpack_px(a.lh(4 + i)); return r; }

// --- integer arithmetic ----------------------------------------------------
#define RFOM_EW(name, field, n, expr)                                            \
    RFOM_FORCEINLINE v128 name(const v128& a, const v128& b) {                  \
        v128 r; RFOM_V_LOOP(n) { auto x = a.field[i]; auto y = b.field[i]; r.field[i] = (expr); } return r; \
    }
#define RFOM_EWS(name, field, n, T, expr)                                        \
    RFOM_FORCEINLINE v128 name(const v128& a, const v128& b, u8& sat) {         \
        v128 r; RFOM_V_LOOP(n) { s64 x = a.field[i]; s64 y = b.field[i]; r.field[i] = clampv<T>((expr), sat); } return r; \
    }
RFOM_EW(vaddubm, b, 16, u8(x + y)) RFOM_EW(vadduhm, h, 8, u16(x + y)) RFOM_EW(vadduwm, w, 4, u32(x + y))
RFOM_EW(vsububm, b, 16, u8(x - y)) RFOM_EW(vsubuhm, h, 8, u16(x - y)) RFOM_EW(vsubuwm, w, 4, u32(x - y))
RFOM_EWS(vaddubs, b, 16, u8, x + y) RFOM_EWS(vadduhs, h, 8, u16, x + y) RFOM_EWS(vadduws, w, 4, u32, x + y)
RFOM_EWS(vaddsbs, sb, 16, s8, x + y) RFOM_EWS(vaddshs, sh, 8, s16, x + y) RFOM_EWS(vaddsws, sw, 4, s32, x + y)
RFOM_EWS(vsububs, b, 16, u8, x - y) RFOM_EWS(vsubuhs, h, 8, u16, x - y) RFOM_EWS(vsubuws, w, 4, u32, x - y)
RFOM_EWS(vsubsbs, sb, 16, s8, x - y) RFOM_EWS(vsubshs, sh, 8, s16, x - y) RFOM_EWS(vsubsws, sw, 4, s32, x - y)
RFOM_EW(vaddcuw, w, 4, u32((u64(x) + u64(y)) >> 32))
RFOM_EW(vsubcuw, w, 4, u32(x >= y ? 1 : 0))
RFOM_EW(vavgub, b, 16, u8((u32(x) + y + 1) >> 1)) RFOM_EW(vavguh, h, 8, u16((u32(x) + y + 1) >> 1)) RFOM_EW(vavguw, w, 4, u32((u64(x) + y + 1) >> 1))
RFOM_EW(vavgsb, sb, 16, s8((s32(x) + y + 1) >> 1)) RFOM_EW(vavgsh, sh, 8, s16((s32(x) + y + 1) >> 1)) RFOM_EW(vavgsw, sw, 4, s32((s64(x) + y + 1) >> 1))
RFOM_EW(vmaxub, b, 16, std::max(x, y)) RFOM_EW(vmaxuh, h, 8, std::max(x, y)) RFOM_EW(vmaxuw, w, 4, std::max(x, y))
RFOM_EW(vmaxsb, sb, 16, std::max(x, y)) RFOM_EW(vmaxsh, sh, 8, std::max(x, y)) RFOM_EW(vmaxsw, sw, 4, std::max(x, y))
RFOM_EW(vminub, b, 16, std::min(x, y)) RFOM_EW(vminuh, h, 8, std::min(x, y)) RFOM_EW(vminuw, w, 4, std::min(x, y))
RFOM_EW(vminsb, sb, 16, std::min(x, y)) RFOM_EW(vminsh, sh, 8, std::min(x, y)) RFOM_EW(vminsw, sw, 4, std::min(x, y))
RFOM_EW(vslb, b, 16, u8(x << (y & 7))) RFOM_EW(vslh, h, 8, u16(x << (y & 15))) RFOM_EW(vslw, w, 4, u32(x << (y & 31)))
RFOM_EW(vsrb, b, 16, u8(x >> (y & 7))) RFOM_EW(vsrh, h, 8, u16(x >> (y & 15))) RFOM_EW(vsrw, w, 4, u32(x >> (y & 31)))
RFOM_EW(vsrab, sb, 16, s8(x >> (y & 7))) RFOM_EW(vsrah, sh, 8, s16(x >> (y & 15))) RFOM_EW(vsraw, sw, 4, s32(x >> (y & 31)))
RFOM_EW(vrlb, b, 16, u8((x << (y & 7)) | (x >> ((8 - (y & 7)) & 7))))
RFOM_EW(vrlh, h, 8, u16((x << (y & 15)) | (x >> ((16 - (y & 15)) & 15))))
RFOM_EW(vrlw, w, 4, rotl32(x, y & 31))
// compares (element masks)
RFOM_EW(vcmpequb, b, 16, u8(x == y ? 0xFF : 0)) RFOM_EW(vcmpequh, h, 8, u16(x == y ? 0xFFFF : 0)) RFOM_EW(vcmpequw, w, 4, u32(x == y ? ~0u : 0))
RFOM_EW(vcmpgtub, b, 16, u8(x > y ? 0xFF : 0)) RFOM_EW(vcmpgtuh, h, 8, u16(x > y ? 0xFFFF : 0)) RFOM_EW(vcmpgtuw, w, 4, u32(x > y ? ~0u : 0))
RFOM_EW(vcmpgtsb, sb, 16, s8(x > y ? -1 : 0)) RFOM_EW(vcmpgtsh, sh, 8, s16(x > y ? -1 : 0)) RFOM_EW(vcmpgtsw, sw, 4, s32(x > y ? -1 : 0))

// multiply even/odd (logical element numbering)
#define RFOM_MULEO(name, src, dst, T, n, off)                                    \
    RFOM_FORCEINLINE v128 name(const v128& a, const v128& b) {                  \
        v128 r; for (int i = 0; i < n; i++) r.dst(i) = static_cast<T>(a.src(2 * i + off)) * static_cast<T>(b.src(2 * i + off)); return r; \
    }
RFOM_MULEO(vmuleub, lb, lh, u32, 8, 0) RFOM_MULEO(vmuloub, lb, lh, u32, 8, 1)
RFOM_MULEO(vmulesb, lsb, lsh, s32, 8, 0) RFOM_MULEO(vmulosb, lsb, lsh, s32, 8, 1)
RFOM_MULEO(vmuleuh, lh, lw, u32, 4, 0) RFOM_MULEO(vmulouh, lh, lw, u32, 4, 1)
RFOM_MULEO(vmulesh, lsh, lsw, s32, 4, 0) RFOM_MULEO(vmulosh, lsh, lsw, s32, 4, 1)
#undef RFOM_MULEO

RFOM_FORCEINLINE v128 vmhaddshs(const v128& a, const v128& b, const v128& c, u8& sat) {
    v128 r; RFOM_V_LOOP(8) r.sh[i] = clampv<s16>(((s32(a.sh[i]) * b.sh[i]) >> 15) + c.sh[i], sat); return r;
}
RFOM_FORCEINLINE v128 vmhraddshs(const v128& a, const v128& b, const v128& c, u8& sat) {
    v128 r; RFOM_V_LOOP(8) r.sh[i] = clampv<s16>(((s32(a.sh[i]) * b.sh[i] + 0x4000) >> 15) + c.sh[i], sat); return r;
}
RFOM_FORCEINLINE v128 vmladduhm(const v128& a, const v128& b, const v128& c) {
    v128 r; RFOM_V_LOOP(8) r.h[i] = u16(u32(a.h[i]) * b.h[i] + c.h[i]); return r;
}
RFOM_FORCEINLINE v128 vmsumubm(const v128& a, const v128& b, const v128& c) {
    v128 r; for (int i = 0; i < 4; i++) { u32 s = c.lw(i); for (int j = 0; j < 4; j++) s += u32(a.lb(4 * i + j)) * b.lb(4 * i + j); r.lw(i) = s; } return r;
}
RFOM_FORCEINLINE v128 vmsummbm(const v128& a, const v128& b, const v128& c) {
    v128 r; for (int i = 0; i < 4; i++) { s32 s = c.lsw(i); for (int j = 0; j < 4; j++) s += s32(a.lsb(4 * i + j)) * s32(b.lb(4 * i + j)); r.lsw(i) = s; } return r;
}
RFOM_FORCEINLINE v128 vmsumuhm(const v128& a, const v128& b, const v128& c) {
    v128 r; for (int i = 0; i < 4; i++) { u32 s = c.lw(i); for (int j = 0; j < 2; j++) s += u32(a.lh(2 * i + j)) * b.lh(2 * i + j); r.lw(i) = s; } return r;
}
RFOM_FORCEINLINE v128 vmsumuhs(const v128& a, const v128& b, const v128& c, u8& sat) {
    v128 r; for (int i = 0; i < 4; i++) { s64 s = c.lw(i); for (int j = 0; j < 2; j++) s += s64(a.lh(2 * i + j)) * b.lh(2 * i + j); r.lw(i) = clampv<u32>(s, sat); } return r;
}
RFOM_FORCEINLINE v128 vmsumshm(const v128& a, const v128& b, const v128& c) {
    v128 r; for (int i = 0; i < 4; i++) { s32 s = c.lsw(i); for (int j = 0; j < 2; j++) s += s32(a.lsh(2 * i + j)) * b.lsh(2 * i + j); r.lsw(i) = s; } return r;
}
RFOM_FORCEINLINE v128 vmsumshs(const v128& a, const v128& b, const v128& c, u8& sat) {
    v128 r; for (int i = 0; i < 4; i++) { s64 s = c.lsw(i); for (int j = 0; j < 2; j++) s += s64(a.lsh(2 * i + j)) * b.lsh(2 * i + j); r.lsw(i) = clampv<s32>(s, sat); } return r;
}
RFOM_FORCEINLINE v128 vsum4ubs(const v128& a, const v128& b, u8& sat) {
    v128 r; for (int i = 0; i < 4; i++) { s64 s = b.lw(i); for (int j = 0; j < 4; j++) s += a.lb(4 * i + j); r.lw(i) = clampv<u32>(s, sat); } return r;
}
RFOM_FORCEINLINE v128 vsum4sbs(const v128& a, const v128& b, u8& sat) {
    v128 r; for (int i = 0; i < 4; i++) { s64 s = b.lsw(i); for (int j = 0; j < 4; j++) s += a.lsb(4 * i + j); r.lsw(i) = clampv<s32>(s, sat); } return r;
}
RFOM_FORCEINLINE v128 vsum4shs(const v128& a, const v128& b, u8& sat) {
    v128 r; for (int i = 0; i < 4; i++) { s64 s = b.lsw(i); for (int j = 0; j < 2; j++) s += a.lsh(2 * i + j); r.lsw(i) = clampv<s32>(s, sat); } return r;
}
RFOM_FORCEINLINE v128 vsum2sws(const v128& a, const v128& b, u8& sat) {
    v128 r{};
    r.lsw(1) = clampv<s32>(s64(a.lsw(0)) + a.lsw(1) + b.lsw(1), sat);
    r.lsw(3) = clampv<s32>(s64(a.lsw(2)) + a.lsw(3) + b.lsw(3), sat);
    return r;
}
RFOM_FORCEINLINE v128 vsumsws(const v128& a, const v128& b, u8& sat) {
    v128 r{};
    r.lsw(3) = clampv<s32>(s64(a.lsw(0)) + a.lsw(1) + a.lsw(2) + a.lsw(3) + b.lsw(3), sat);
    return r;
}

// --- floating point --------------------------------------------------------
// Non-Java mode (VSCR[NJ] = 1, the PS3's setting): denormal inputs and results of the vector
// float instructions are zero (sign kept). Without it, R2's matrix orthonormalisation took the
// reciprocal square root of a denormal (~2.6e-39 -> 2e19 instead of +inf / its zero fallback);
// the corrupt matrix reached the loose-attachment SPU job, whose loop counts then came from float
// data and the game stalled at the same spot of the level after Airfield (2026-10-26).
// (mtvscr's NJ bit is kept in the context but not consulted: the game never clears it.)
RFOM_FORCEINLINE f32 nj(f32 x) {
    u32 b = std::bit_cast<u32>(x);
    return (b & 0x7F800000u) == 0 ? std::bit_cast<f32>(b & 0x80000000u) : x;
}
#define RFOM_EWF(name, expr)                                                     \
    RFOM_FORCEINLINE v128 name(const v128& a, const v128& b) {                  \
        v128 r; RFOM_V_LOOP(4) { f32 x = nj(a.f[i]); f32 y = nj(b.f[i]); r.f[i] = nj(expr); } return r; \
    }
RFOM_EWF(vaddfp, x + y) RFOM_EWF(vsubfp, x - y)
RFOM_EWF(vmaxfp, (std::isnan(x) || std::isnan(y)) ? (std::isnan(x) ? x : y) : std::max(x, y))
RFOM_EWF(vminfp, (std::isnan(x) || std::isnan(y)) ? (std::isnan(x) ? x : y) : std::min(x, y))
RFOM_FORCEINLINE v128 vmaddfp(const v128& a, const v128& c, const v128& b) {
    v128 r; RFOM_V_LOOP(4) r.f[i] = nj(std::fma(nj(a.f[i]), nj(c.f[i]), nj(b.f[i]))); return r;  // fused on Cell
}
RFOM_FORCEINLINE v128 vnmsubfp(const v128& a, const v128& c, const v128& b) {
    v128 r; RFOM_V_LOOP(4) r.f[i] = nj(-std::fma(nj(a.f[i]), nj(c.f[i]), -nj(b.f[i]))); return r;
}
#define RFOM_UF(name, expr)                                                      \
    RFOM_FORCEINLINE v128 name(const v128& b) { v128 r; RFOM_V_LOOP(4) { f32 x = nj(b.f[i]); r.f[i] = nj(expr); } return r; }
RFOM_UF(vrefp, 1.0f / x) RFOM_UF(vrsqrtefp, 1.0f / std::sqrt(x))
RFOM_UF(vexptefp, std::exp2(x)) RFOM_UF(vlogefp, std::log2(x))
RFOM_UF(vrfin, std::nearbyint(x)) RFOM_UF(vrfiz, std::trunc(x)) RFOM_UF(vrfip, std::ceil(x)) RFOM_UF(vrfim, std::floor(x))
RFOM_FORCEINLINE v128 vcfsx(const v128& b, u32 uimm) { v128 r; f32 s = std::ldexp(1.0f, -int(uimm)); RFOM_V_LOOP(4) r.f[i] = nj(f32(b.sw[i]) * s); return r; }
RFOM_FORCEINLINE v128 vcfux(const v128& b, u32 uimm) { v128 r; f32 s = std::ldexp(1.0f, -int(uimm)); RFOM_V_LOOP(4) r.f[i] = nj(f32(b.w[i]) * s); return r; }
RFOM_FORCEINLINE v128 vctsxs(const v128& b, u32 uimm, u8& sat) {
    v128 r;
    RFOM_V_LOOP(4) {
        f64 x = f64(b.f[i]) * std::ldexp(1.0, int(uimm));
        if (std::isnan(x)) { r.sw[i] = 0; sat = 1; continue; }
        x = std::trunc(x);
        if (x > 2147483647.0) { r.sw[i] = 0x7FFFFFFF; sat = 1; }
        else if (x < -2147483648.0) { r.sw[i] = s32(0x80000000u); sat = 1; }
        else r.sw[i] = s32(x);
    }
    return r;
}
RFOM_FORCEINLINE v128 vctuxs(const v128& b, u32 uimm, u8& sat) {
    v128 r;
    RFOM_V_LOOP(4) {
        f64 x = f64(b.f[i]) * std::ldexp(1.0, int(uimm));
        if (std::isnan(x)) { r.w[i] = 0; sat = 1; continue; }
        x = std::trunc(x);
        if (x > 4294967295.0) { r.w[i] = 0xFFFFFFFFu; sat = 1; }
        else if (x < 0.0) { r.w[i] = 0; sat = 1; }
        else r.w[i] = u32(x);
    }
    return r;
}
#define RFOM_CMPF(name, expr)                                                    \
    RFOM_FORCEINLINE v128 name(const v128& a, const v128& b) {                  \
        v128 r; RFOM_V_LOOP(4) { f32 x = nj(a.f[i]); f32 y = nj(b.f[i]); r.w[i] = (expr) ? ~0u : 0u; } return r; \
    }
RFOM_CMPF(vcmpeqfp, x == y) RFOM_CMPF(vcmpgefp, x >= y) RFOM_CMPF(vcmpgtfp, x > y)
RFOM_FORCEINLINE v128 vcmpbfp(const v128& a, const v128& b) {
    v128 r;
    RFOM_V_LOOP(4) {
        f32 x = nj(a.f[i]), y = nj(b.f[i]);
        u32 v = 0;
        if (!(x <= y)) v |= 0x80000000u;
        if (!(x >= -y)) v |= 0x40000000u;
        r.w[i] = v;
    }
    return r;
}
// CR6 update for vector compares with Rc=1.
RFOM_FORCEINLINE void cr6_update(PPUContext& ctx, const v128& r) {
    bool all = (r.d[0] == ~0ull) && (r.d[1] == ~0ull);
    bool none = (r.d[0] == 0) && (r.d[1] == 0);
    ctx.cr[6].lt = all; ctx.cr[6].gt = 0; ctx.cr[6].eq = none; ctx.cr[6].so = 0;
}
RFOM_FORCEINLINE void cr6_update_bounds(PPUContext& ctx, const v128& r) {
    bool none = (r.d[0] == 0) && (r.d[1] == 0);
    ctx.cr[6].lt = 0; ctx.cr[6].gt = 0; ctx.cr[6].eq = none; ctx.cr[6].so = 0;
}

RFOM_FORCEINLINE v128 mfvscr(const PPUContext& ctx) { v128 r{}; r.lw(3) = (u32(ctx.vscr_nj) << 16) | ctx.vscr_sat; return r; }
RFOM_FORCEINLINE void mtvscr(PPUContext& ctx, const v128& b) { u32 x = b.lw(3); ctx.vscr_nj = (x >> 16) & 1; ctx.vscr_sat = x & 1; }

#undef RFOM_EW
#undef RFOM_EWS
#undef RFOM_EWF
#undef RFOM_UF
#undef RFOM_CMPF
#undef RFOM_V_LOOP

} // namespace rfom::vmx
