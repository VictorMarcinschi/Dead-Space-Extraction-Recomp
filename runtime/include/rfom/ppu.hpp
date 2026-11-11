// PPU (Cell PowerPC Processing Unit) execution context and helpers used by
// recompiled code. Everything here must be header-only and inlinable: the
// generated translation units include this file and nothing else.
#pragma once
#include "types.hpp"
#include <atomic>
#include <bit>
#include <cmath>
#include <limits>

namespace rfom {

// 128-bit vector register. Storage is the big-endian register image with the
// 16 bytes reversed, so lanes hold native-endian values in reversed order:
// logical (PowerPC) element i of an N-element vector lives at host index N-1-i.
// Element-wise operations therefore need no index mapping at all.
struct alignas(16) v128 {
    union {
        u8 b[16];
        s8 sb[16];
        u16 h[8];
        s16 sh[8];
        u32 w[4];
        s32 sw[4];
        u64 d[2];
        f32 f[4];
    };
    // Logical (big-endian numbered) element accessors.
    RFOM_FORCEINLINE u8& lb(int i) { return b[15 - i]; }
    RFOM_FORCEINLINE u16& lh(int i) { return h[7 - i]; }
    RFOM_FORCEINLINE u32& lw(int i) { return w[3 - i]; }
    RFOM_FORCEINLINE f32& lf(int i) { return f[3 - i]; }
    RFOM_FORCEINLINE s8& lsb(int i) { return sb[15 - i]; }
    RFOM_FORCEINLINE s16& lsh(int i) { return sh[7 - i]; }
    RFOM_FORCEINLINE s32& lsw(int i) { return sw[3 - i]; }
    RFOM_FORCEINLINE u8 lb(int i) const { return b[15 - i]; }
    RFOM_FORCEINLINE u16 lh(int i) const { return h[7 - i]; }
    RFOM_FORCEINLINE u32 lw(int i) const { return w[3 - i]; }
    RFOM_FORCEINLINE f32 lf(int i) const { return f[3 - i]; }
    RFOM_FORCEINLINE s8 lsb(int i) const { return sb[15 - i]; }
    RFOM_FORCEINLINE s16 lsh(int i) const { return sh[7 - i]; }
    RFOM_FORCEINLINE s32 lsw(int i) const { return sw[3 - i]; }
};
static_assert(sizeof(v128) == 16);

struct CRField {
    u8 lt, gt, eq, so;
};

struct PPUContext;
using PPUFunc = void (*)(PPUContext&, u8* base);

// Thrown by recompiled code right after a guest longjmp restored the registers (rfom-recomp config
// "longjmp_call"); caught by the function with the matching "setjmp_call" (restored r1 = its frame).
struct GuestLongjmp {};

struct PPUContext {
    u64 r[32];
    f64 f[32];
    v128 v[32];
    CRField cr[8];
    u64 lr;
    u64 ctr;
    u8 xer_so, xer_ov, xer_ca, xer_bc;
    u32 fpscr;
    u8 vscr_sat, vscr_nj;
    u32 vrsave;
    // lwarx/ldarx reservation
    u32 res_addr;
    u64 res_value;
    u8 res_valid;
    u8 res_size;
    u32 res_version;  // the line's write version at lwarx (reservations cover the 128-byte line)
    // bookkeeping
    u32 cia;        // last known guest address (debugging only)
    u32 thread_id;  // runtime thread id
    void* thread;   // runtime-private thread object
};

// ---------------------------------------------------------------------------
// Runtime services implemented in the runtime library.
[[noreturn]] void fatal(const char* fmt, ...);
void call_indirect(PPUContext& ctx, u8* base, u64 target);
void syscall(PPUContext& ctx, u8* base);
void trap(PPUContext& ctx, u8* base, u32 addr);
void unimplemented_insn(PPUContext& ctx, u8* base, u32 addr, u32 insn);
u64 get_timebase();
void update_fp_rounding(u32 fpscr);
// Game hooks: recomp config "hook <addr>" emits guest_hook(ctx, base, addr) before that
// instruction; the runtime calls the handler registered for the address (register_guest_hook).
void guest_hook(PPUContext& ctx, u8* base, u32 addr);
using GuestHookFn = void (*)(PPUContext& ctx, u8* base);
void register_guest_hook(u32 addr, GuestHookFn fn);
// Function-entry tracing (only emitted by `rfom-recomp --trace-funcs`).
extern bool g_trace_funcs;
void trace_func_enter(PPUContext& ctx, u32 addr);
RFOM_FORCEINLINE void trace_enter(PPUContext& ctx, u32 addr) {
    if (g_trace_funcs) [[unlikely]] trace_func_enter(ctx, addr);
}

// ---------------------------------------------------------------------------
// Guest memory access. The guest has a 32-bit address space mapped at `base`.
RFOM_FORCEINLINE u8* gptr(u8* base, u64 ea) { return base + static_cast<u32>(ea); }

// Memory-mapped I/O: 32-bit accesses at 0xE0000000 and above go to the runtime, which
// emulates raw SPU problem-state registers and passes everything else (raw SPU local
// stores, ...) to memory. MMIO registers are 32-bit; other access sizes there reach the
// uncommitted register pages and fault loudly.
constexpr u32 kMmioBase = 0xE0000000u;
u32 mmio_ld32(u32 ea);
void mmio_st32(u32 ea, u32 v);

RFOM_FORCEINLINE u8 ld8(u8* base, u64 ea) { return *gptr(base, ea); }
RFOM_FORCEINLINE u16 ld16(u8* base, u64 ea) { u16 v; std::memcpy(&v, gptr(base, ea), 2); return bswap16(v); }
RFOM_FORCEINLINE u32 ld32(u8* base, u64 ea) {
    if (u32(ea) >= kMmioBase) [[unlikely]] return mmio_ld32(u32(ea));
    u32 v; std::memcpy(&v, gptr(base, ea), 4); return bswap32(v);
}
RFOM_FORCEINLINE u64 ld64(u8* base, u64 ea) { u64 v; std::memcpy(&v, gptr(base, ea), 8); return bswap64(v); }
RFOM_FORCEINLINE void st8(u8* base, u64 ea, u8 v) { *gptr(base, ea) = v; }
RFOM_FORCEINLINE void st16(u8* base, u64 ea, u16 v) { v = bswap16(v); std::memcpy(gptr(base, ea), &v, 2); }
RFOM_FORCEINLINE void st32(u8* base, u64 ea, u32 v) {
    if (u32(ea) >= kMmioBase) [[unlikely]] { mmio_st32(u32(ea), v); return; }
    v = bswap32(v); std::memcpy(gptr(base, ea), &v, 4);
}
RFOM_FORCEINLINE void st64(u8* base, u64 ea, u64 v) { v = bswap64(v); std::memcpy(gptr(base, ea), &v, 8); }
// Byte-reversed (little-endian) accessors: lwbrx & friends.
RFOM_FORCEINLINE u16 ld16r(u8* base, u64 ea) { u16 v; std::memcpy(&v, gptr(base, ea), 2); return v; }
RFOM_FORCEINLINE u32 ld32r(u8* base, u64 ea) {
    if (u32(ea) >= kMmioBase) [[unlikely]] return bswap32(mmio_ld32(u32(ea)));
    u32 v; std::memcpy(&v, gptr(base, ea), 4); return v;
}
RFOM_FORCEINLINE u64 ld64r(u8* base, u64 ea) { u64 v; std::memcpy(&v, gptr(base, ea), 8); return v; }
RFOM_FORCEINLINE void st16r(u8* base, u64 ea, u16 v) { std::memcpy(gptr(base, ea), &v, 2); }
RFOM_FORCEINLINE void st32r(u8* base, u64 ea, u32 v) {
    if (u32(ea) >= kMmioBase) [[unlikely]] { mmio_st32(u32(ea), bswap32(v)); return; }
    std::memcpy(gptr(base, ea), &v, 4);
}
RFOM_FORCEINLINE void st64r(u8* base, u64 ea, u64 v) { std::memcpy(gptr(base, ea), &v, 8); }

RFOM_FORCEINLINE f64 ldfs(u8* base, u64 ea) { return static_cast<f64>(bit_cast<f32>(ld32(base, ea))); }
RFOM_FORCEINLINE f64 ldfd(u8* base, u64 ea) { return bit_cast<f64>(ld64(base, ea)); }
RFOM_FORCEINLINE void stfs(u8* base, u64 ea, f64 v) { st32(base, ea, bit_cast<u32>(static_cast<f32>(v))); }
RFOM_FORCEINLINE void stfd(u8* base, u64 ea, f64 v) { st64(base, ea, bit_cast<u64>(v)); }

// ---------------------------------------------------------------------------
// Condition register helpers.
RFOM_FORCEINLINE void cr_set_s(CRField& c, s64 a, s64 b, u8 so) {
    c.lt = a < b; c.gt = a > b; c.eq = a == b; c.so = so;
}
RFOM_FORCEINLINE void cr_set_u(CRField& c, u64 a, u64 b, u8 so) {
    c.lt = a < b; c.gt = a > b; c.eq = a == b; c.so = so;
}
RFOM_FORCEINLINE void cr_set_f(CRField& c, f64 a, f64 b) {
    if (std::isnan(a) || std::isnan(b)) { c.lt = 0; c.gt = 0; c.eq = 0; c.so = 1; }
    else { c.lt = a < b; c.gt = a > b; c.eq = a == b; c.so = 0; }
}
RFOM_FORCEINLINE u32 cr_pack(const PPUContext& ctx) {
    u32 v = 0;
    for (int i = 0; i < 8; i++) {
        const CRField& c = ctx.cr[i];
        v |= (u32(c.lt) << 3 | u32(c.gt) << 2 | u32(c.eq) << 1 | u32(c.so)) << (28 - 4 * i);
    }
    return v;
}
RFOM_FORCEINLINE void cr_unpack_field(PPUContext& ctx, int i, u32 v) {
    u32 n = (v >> (28 - 4 * i)) & 0xF;
    ctx.cr[i].lt = (n >> 3) & 1; ctx.cr[i].gt = (n >> 2) & 1;
    ctx.cr[i].eq = (n >> 1) & 1; ctx.cr[i].so = n & 1;
}
RFOM_FORCEINLINE void mtcrf(PPUContext& ctx, u32 mask, u32 v) {
    for (int i = 0; i < 8; i++)
        if (mask & (0x80u >> i)) cr_unpack_field(ctx, i, v);
}
RFOM_FORCEINLINE u8& cr_bit(PPUContext& ctx, int bit) {
    CRField& c = ctx.cr[bit >> 2];
    switch (bit & 3) {
    case 0: return c.lt;
    case 1: return c.gt;
    case 2: return c.eq;
    default: return c.so;
    }
}

RFOM_FORCEINLINE u64 xer_pack(const PPUContext& ctx) {
    return (u64(ctx.xer_so) << 31) | (u64(ctx.xer_ov) << 30) | (u64(ctx.xer_ca) << 29) | ctx.xer_bc;
}
RFOM_FORCEINLINE void xer_unpack(PPUContext& ctx, u64 v) {
    ctx.xer_so = (v >> 31) & 1; ctx.xer_ov = (v >> 30) & 1; ctx.xer_ca = (v >> 29) & 1; ctx.xer_bc = v & 0x7F;
}

// ---------------------------------------------------------------------------
// Integer helpers.
RFOM_FORCEINLINE u64 rotl64(u64 x, u32 n) { n &= 63; return n ? (x << n) | (x >> (64 - n)) : x; }
RFOM_FORCEINLINE u32 rotl32(u32 x, u32 n) { n &= 31; return n ? (x << n) | (x >> (32 - n)) : x; }
// 32-bit rotate with the result duplicated into both halves (rlw* semantics).
RFOM_FORCEINLINE u64 rotl32d(u64 x, u32 n) { u64 r = rotl32(static_cast<u32>(x), n); return r | (r << 32); }

RFOM_FORCEINLINE u64 mask64(u32 mb, u32 me) {
    u64 m1 = ~0ull >> mb;
    u64 m2 = ~0ull << (63 - me);
    return mb <= me ? (m1 & m2) : (m1 | m2);
}

RFOM_FORCEINLINE u64 add_ca(u64 a, u64 b, u8& ca) { u64 r = a + b; ca = r < a; return r; }
RFOM_FORCEINLINE u64 adde_ca(u64 a, u64 b, u8& ca) {
    u64 r = a + b; u8 c1 = r < a;
    u64 r2 = r + ca; u8 c2 = r2 < r;
    ca = c1 | c2; return r2;
}
// Overflow helpers for o-forms.
RFOM_FORCEINLINE void set_ov(PPUContext& ctx, bool ov) { ctx.xer_ov = ov; ctx.xer_so |= ov; }
RFOM_FORCEINLINE bool add_ov(u64 a, u64 b, u64 r) { return ((~(a ^ b)) & (a ^ r)) >> 63; }

RFOM_FORCEINLINE u64 mulhdu(u64 a, u64 b) {
#if defined(_MSC_VER) && !defined(__clang__)
    return __umulh(a, b);
#else
    return static_cast<u64>((static_cast<unsigned __int128>(a) * b) >> 64);
#endif
}
RFOM_FORCEINLINE s64 mulhd(s64 a, s64 b) {
#if defined(_MSC_VER) && !defined(__clang__)
    return __mulh(a, b);
#else
    return static_cast<s64>((static_cast<__int128>(a) * b) >> 64);
#endif
}

RFOM_FORCEINLINE u64 divw(u64 a, u64 b) {
    s32 x = s32(a), y = s32(b);
    if (y == 0 || (x == std::numeric_limits<s32>::min() && y == -1)) return 0;
    return u32(x / y);
}
RFOM_FORCEINLINE u64 divwu(u64 a, u64 b) { u32 y = u32(b); return y ? u32(u32(a) / y) : 0; }
RFOM_FORCEINLINE u64 divd(u64 a, u64 b) {
    s64 x = s64(a), y = s64(b);
    if (y == 0 || (x == std::numeric_limits<s64>::min() && y == -1)) return 0;
    return u64(x / y);
}
RFOM_FORCEINLINE u64 divdu(u64 a, u64 b) { return b ? a / b : 0; }

RFOM_FORCEINLINE u64 slw(u64 s, u64 b) { u32 n = b & 63; return n > 31 ? 0 : u32(u32(s) << n); }
RFOM_FORCEINLINE u64 srw(u64 s, u64 b) { u32 n = b & 63; return n > 31 ? 0 : u32(s) >> n; }
RFOM_FORCEINLINE u64 sld(u64 s, u64 b) { u32 n = b & 127; return n > 63 ? 0 : s << n; }
RFOM_FORCEINLINE u64 srd(u64 s, u64 b) { u32 n = b & 127; return n > 63 ? 0 : s >> n; }
RFOM_FORCEINLINE u64 sraw(u64 s, u64 b, u8& ca) {
    s32 v = s32(s); u32 n = b & 63;
    if (n > 31) { ca = v < 0; return u64(s64(v < 0 ? -1 : 0)); }
    s32 r = v >> n;
    ca = (v < 0) && n && (u32(v) & ((1u << n) - 1));
    return u64(s64(r));
}
RFOM_FORCEINLINE u64 srad(u64 s, u64 b, u8& ca) {
    s64 v = s64(s); u32 n = b & 127;
    if (n > 63) { ca = v < 0; return v < 0 ? ~0ull : 0; }
    s64 r = v >> n;
    ca = (v < 0) && n && (u64(v) & ((1ull << n) - 1));
    return u64(r);
}

RFOM_FORCEINLINE u64 cntlzw(u64 v) { return std::countl_zero(u32(v)); }
RFOM_FORCEINLINE u64 cntlzd(u64 v) { return std::countl_zero(v); }

// Trap condition evaluation for tw/td (TO field).
RFOM_FORCEINLINE bool trap_cond(u32 to, s64 a, s64 b) {
    return ((to & 16) && a < b) || ((to & 8) && a > b) || ((to & 4) && a == b) ||
           ((to & 2) && u64(a) < u64(b)) || ((to & 1) && u64(a) > u64(b));
}

// Atomic reservations (lwarx/stwcx., ldarx/stdcx.). Conditional stores take the
// same per-128-byte-line lock as SPU atomics (spu_channels.cpp), so an SPU putllc
// cannot interleave with a PPU store-conditional on the same line.
void reservation_lock(u32 addr);
void reservation_unlock(u32 addr, bool written);
// RFOM_CHAOS="<per mille>:<max us>" (testing, runtime.cpp): random short delays at PPU/SPU
// synchronisation points to make timing races reproducible. Off: one predictable branch.
extern bool g_chaos;
void chaos_delay(int site);
// Write version of addr's 128-byte line (spu_channels.cpp): bumped by every SPU put / putllc /
// putlluc and successful store-conditional. A reservation covers the whole line, as on the Cell:
// stwcx./stdcx. fail if anything we can see wrote the line since lwarx, not only their own word.
u32 reservation_version(u32 addr);
RFOM_FORCEINLINE u64 lwarx(PPUContext& ctx, u8* base, u64 ea) {
    u32 a = u32(ea);
    ctx.res_version = reservation_version(a);
    std::atomic_ref<u32> ref(*reinterpret_cast<u32*>(base + a));
    u32 raw = ref.load(std::memory_order_acquire);
    ctx.res_addr = a; ctx.res_value = raw; ctx.res_valid = 1; ctx.res_size = 4;
    if (RFOM_UNLIKELY(g_chaos)) chaos_delay(1);
    return bswap32(raw);
}
RFOM_FORCEINLINE u64 ldarx(PPUContext& ctx, u8* base, u64 ea) {
    u32 a = u32(ea);
    ctx.res_version = reservation_version(a);
    std::atomic_ref<u64> ref(*reinterpret_cast<u64*>(base + a));
    u64 raw = ref.load(std::memory_order_acquire);
    ctx.res_addr = a; ctx.res_value = raw; ctx.res_valid = 1; ctx.res_size = 8;
    if (RFOM_UNLIKELY(g_chaos)) chaos_delay(1);
    return bswap64(raw);
}
RFOM_FORCEINLINE void stwcx(PPUContext& ctx, u8* base, u64 ea, u64 v) {
    u32 a = u32(ea);
    bool ok = false;
    if (ctx.res_valid && ctx.res_addr == a && ctx.res_size == 4) {
        if (RFOM_UNLIKELY(g_chaos)) chaos_delay(2);
        std::atomic_ref<u32> ref(*reinterpret_cast<u32*>(base + a));
        u32 expected = u32(ctx.res_value);
        reservation_lock(a);
        ok = reservation_version(a) == ctx.res_version &&
             ref.compare_exchange_strong(expected, bswap32(u32(v)), std::memory_order_acq_rel);
        reservation_unlock(a, ok);
    }
    ctx.res_valid = 0;
    ctx.cr[0].lt = 0; ctx.cr[0].gt = 0; ctx.cr[0].eq = ok; ctx.cr[0].so = ctx.xer_so;
}
RFOM_FORCEINLINE void stdcx(PPUContext& ctx, u8* base, u64 ea, u64 v) {
    u32 a = u32(ea);
    bool ok = false;
    if (ctx.res_valid && ctx.res_addr == a && ctx.res_size == 8) {
        if (RFOM_UNLIKELY(g_chaos)) chaos_delay(2);
        std::atomic_ref<u64> ref(*reinterpret_cast<u64*>(base + a));
        u64 expected = ctx.res_value;
        reservation_lock(a);
        ok = reservation_version(a) == ctx.res_version &&
             ref.compare_exchange_strong(expected, bswap64(v), std::memory_order_acq_rel);
        reservation_unlock(a, ok);
    }
    ctx.res_valid = 0;
    ctx.cr[0].lt = 0; ctx.cr[0].gt = 0; ctx.cr[0].eq = ok; ctx.cr[0].so = ctx.xer_so;
}

// Data cache block zero: Cell PPU cache lines are 128 bytes.
RFOM_FORCEINLINE void dcbz(u8* base, u64 ea) { std::memset(gptr(base, ea & ~127ull), 0, 128); }

// String / multiple word loads (rare, kept out of line in spirit).
inline void lswi(PPUContext& ctx, u8* base, u32 rd, u64 ea, u32 nb) {
    if (nb == 0) nb = 32;
    u32 r = rd - 1, i = 0;
    while (nb > 0) {
        if (i == 0) { r = (r + 1) & 31; ctx.r[r] = 0; }
        ctx.r[r] |= u64(ld8(base, ea)) << (24 - i);
        i = (i + 8) & 31; ea++; nb--;
    }
}
inline void stswi(PPUContext& ctx, u8* base, u32 rs, u64 ea, u32 nb) {
    if (nb == 0) nb = 32;
    u32 r = rs - 1, i = 0;
    while (nb > 0) {
        if (i == 0) r = (r + 1) & 31;
        st8(base, ea, u8(ctx.r[r] >> (24 - i)));
        i = (i + 8) & 31; ea++; nb--;
    }
}

// ---------------------------------------------------------------------------
// Floating point helpers.
RFOM_FORCEINLINE f64 to_single(f64 v) { return static_cast<f64>(static_cast<f32>(v)); }
RFOM_FORCEINLINE f64 fsel(f64 a, f64 b, f64 c) { return a >= 0.0 ? c : b; }
RFOM_FORCEINLINE f64 fabs_(f64 a) { return bit_cast<f64>(bit_cast<u64>(a) & ~(1ull << 63)); }
RFOM_FORCEINLINE f64 fneg_(f64 a) { return bit_cast<f64>(bit_cast<u64>(a) ^ (1ull << 63)); }
RFOM_FORCEINLINE f64 fnabs_(f64 a) { return bit_cast<f64>(bit_cast<u64>(a) | (1ull << 63)); }

template <class I>
RFOM_FORCEINLINE I sat_cvt(f64 v) {
    if (std::isnan(v)) return std::numeric_limits<I>::min();
    if (v >= static_cast<f64>(std::numeric_limits<I>::max())) return std::numeric_limits<I>::max();
    if (v <= static_cast<f64>(std::numeric_limits<I>::min())) return std::numeric_limits<I>::min();
    return static_cast<I>(v);
}
// fctiw/fctiwz/fctid/fctidz write an integer image into the FPR.
RFOM_FORCEINLINE f64 fctiw(f64 v) { return bit_cast<f64>(0xFFF8000000000000ull | u32(sat_cvt<s32>(std::nearbyint(v)))); }
RFOM_FORCEINLINE f64 fctiwz(f64 v) { return bit_cast<f64>(0xFFF8000000000000ull | u32(sat_cvt<s32>(std::trunc(v)))); }
RFOM_FORCEINLINE f64 fctid(f64 v) { return bit_cast<f64>(u64(sat_cvt<s64>(std::nearbyint(v)))); }
RFOM_FORCEINLINE f64 fctidz(f64 v) { return bit_cast<f64>(u64(sat_cvt<s64>(std::trunc(v)))); }
RFOM_FORCEINLINE f64 fcfid(f64 v) { return static_cast<f64>(bit_cast<s64>(v)); }
RFOM_FORCEINLINE f64 fres(f64 v) { return to_single(1.0 / v); }
RFOM_FORCEINLINE f64 frsqrte(f64 v) { return 1.0 / std::sqrt(v); }

RFOM_FORCEINLINE void mtfsf(PPUContext& ctx, u32 fm, f64 v) {
    u32 val = u32(bit_cast<u64>(v));
    u32 mask = 0;
    for (int i = 0; i < 8; i++) if (fm & (0x80u >> i)) mask |= 0xFu << (28 - 4 * i);
    u32 old = ctx.fpscr;
    ctx.fpscr = (ctx.fpscr & ~mask) | (val & mask);
    if ((old ^ ctx.fpscr) & 3) update_fp_rounding(ctx.fpscr);
}
RFOM_FORCEINLINE void mtfsfi(PPUContext& ctx, u32 field, u32 imm) {
    u32 sh = 28 - 4 * field;
    u32 old = ctx.fpscr;
    ctx.fpscr = (ctx.fpscr & ~(0xFu << sh)) | ((imm & 0xF) << sh);
    if ((old ^ ctx.fpscr) & 3) update_fp_rounding(ctx.fpscr);
}
RFOM_FORCEINLINE void mtfsb(PPUContext& ctx, u32 bit, bool set) {
    u32 m = 0x80000000u >> bit;
    u32 old = ctx.fpscr;
    ctx.fpscr = set ? (ctx.fpscr | m) : (ctx.fpscr & ~m);
    if ((old ^ ctx.fpscr) & 3) update_fp_rounding(ctx.fpscr);
}

} // namespace rfom

#include "vmx.hpp"
