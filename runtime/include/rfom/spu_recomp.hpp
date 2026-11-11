// Support for SPU code recompiled by rfom-spurecomp: the compiled-function tables the dispatcher
// (spu_dispatch.cpp) uses, and one inline helper per SPU instruction. The helpers implement the
// same semantics as the interpreter (spu_interpreter.cpp, the reference) with SSE/AVX2; the
// generated translation units include this header and nothing else.
//
// Register layout as in spu.hpp: logical element i of an N-element vector is host element N-1-i,
// so element-wise operations map directly onto SSE lanes; the preferred slot is w[3].
#pragma once
#include "spu.hpp"
#include "spu_xfloat.hpp"
#include <immintrin.h>
#include <bit>
#include <cfloat>
#include <cmath>

namespace rfom::spu {

// --- Compiled-function tables ------------------------------------------------------------------
// A compiled function returns the LS address to continue at, or one of the flags below.
using CompiledCode = u32 (*)(SPUContext&, u32 entry);
constexpr u32 kRetExit = 0x80000000;    // | Exit: leave the dispatcher (c.pc and c.exit_code set)
constexpr u32 kRetMiss = 0x40000000;    // | pc: the LS bytes at pc are not this function's
constexpr u32 kRetInterp = 0x20000000;  // | pc: let the interpreter execute from pc (halt, invalid word)
constexpr u32 kMaxCallDepth = 192;      // direct calls nested deeper unwind to the dispatcher
constexpr u32 kMaxJumpChain = 32;       // compiled code jumps straight into the next function below this call depth

struct CodeRange {
    u32 start, size;  // LS address and length of instruction words the function was compiled from
    const u8* bytes;  // those words as they appear in LS (big-endian)
};
// An instruction word verified only under a mask: its immediate is an absolute LS address that
// the game's loaders patch (ila, lqa, stqa), so the compiled code reads the immediate from LS.
struct MaskedWord {
    u32 addr, value, mask;
};
// A block (label to the next label) is the unit of verification: jobs reuse parts of other
// jobs' code areas as data, so a function's unexecuted paths may hold anything.
struct CompiledBlock {
    u32 start;
    const CodeRange* ranges;
    u32 nranges;
    const MaskedWord* masked;
    u32 nmasked;
    u32 reloc;  // 1: relocatable code (CompiledFn::reloc), verified at its addresses + c.blk_reloc[id]
};
struct CompiledFn {
    u32 start;
    CompiledCode code;
    const u32* entries;       // every LS address the function can be entered at (block starts)
    const u32* entry_blocks;  // the block each entry starts
    u32 nentries;
    // 1: job code the game loads at many LS addresses, compiled once position-independently: the
    // dispatcher finds it at any 16-byte offset d by its first words and enters it with c.reloc = d
    u32 reloc;
};
struct CompiledSet {
    const CompiledFn* fns;
    u32 count;
    const CompiledBlock* blocks;
    u32 nblocks;
    const char* description;
};

// Called once at startup by executables that link generated SPU code. Without use_by_default the
// interpreter stays the execution path unless RFOM_SPU_RECOMPILED=1; RFOM_SPU_INTERP=1 always
// forces the interpreter.
void register_compiled(const CompiledSet* set, bool use_by_default);
// Checks block `id` against the LS bytes; on success marks its LS lines and trusts it until the
// next write into code (c.blk_epoch[id] = c.code_epoch). Compiled code checks every block start.
bool verify_block(SPUContext& c, u32 id);
// The same for relocatable code at offset d (c.blk_reloc[id] = d on success).
bool verify_block_at(SPUContext& c, u32 id, u32 d);
// bisl / indirect call: runs the compiled function at `target` (if any) and returns its result,
// else returns `target` so the caller unwinds to the dispatcher.
u32 call_compiled(SPUContext& c, u32 target);
// bi to a register target other than $0 (computed jumps, e.g. brsl / ai / bi): straight into the compiled function at
// target while fewer than kMaxJumpChain calls are nested and no job trace runs (its per-claim records come from the
// dispatcher), else returns target (2026-11-05: HS's job 0x10102B00 left compiled code every few instructions that way).
u32 jump_compiled(SPUContext& c, u32 target);

namespace rc {

using m128i = __m128i;
using m128 = __m128;

RFOM_FORCEINLINE m128i I(const v128& v) { return _mm_load_si128(reinterpret_cast<const m128i*>(&v)); }
RFOM_FORCEINLINE m128 F(const v128& v) { return _mm_load_ps(v.f); }
RFOM_FORCEINLINE v128 V(m128i x) { v128 r; _mm_store_si128(reinterpret_cast<m128i*>(&r), x); return r; }
RFOM_FORCEINLINE v128 V(m128 x) { v128 r; _mm_store_ps(r.f, x); return r; }
RFOM_FORCEINLINE v128 splat(u32 x) { return V(_mm_set1_epi32(int(x))); }
RFOM_FORCEINLINE v128 splat16(u16 x) { return V(_mm_set1_epi16(short(x))); }
RFOM_FORCEINLINE v128 pref(u32 x) { return V(_mm_setr_epi32(0, 0, 0, int(x))); }
RFOM_FORCEINLINE v128 konst(u32 w3, u32 w2, u32 w1, u32 w0) { return V(_mm_setr_epi32(int(w0), int(w1), int(w2), int(w3))); }

// RFOM_SPU_FN_SNAP="<start>[,<start>...]:<dir>[:<count>[:<every>]]" (hex compiled starts): compiled functions starting
// there save LS + registers + entry pc at every <every>th entry (default 50), the first <count> each (default 40), as
// <dir>/fn_<start>_<n>.bin, for rfom.exe --spu-bench (spu_bench.cpp). Every compiled function tests g_fn_watch.
extern bool g_fn_watch;
void fn_entry(SPUContext& c, u32 entry, u32 start);

// Native kernels (rfom-spurecomp --natives; Heavenly Sword: spu_native_hs.cpp): hand-written replacements of hot compiled
// functions, entered once every block of the function verified at offset d. They produce the same LS stores, $3,
// return address and instruction count as the SPU code; volatile registers other than $3 are not reproduced (each
// kernel's call sites are checked to read only $3), so they count c.native_calls and lockstep compares such calls at
// the ABI ($0, $1, $3, $80-$127, LS). RFOM_SPU_NATIVE=0: off (spu_dispatch.cpp).
extern bool g_native_on;
RFOM_FORCEINLINE bool blocks_ok_at(SPUContext& c, u32 first, u32 n, u32 d) {
    for (u32 b = first; b < first + n; b++)
        if ((c.blk_epoch[b] != c.code_epoch || c.blk_reloc[b] != d) && !verify_block_at(c, b, d)) return false;
    return true;
}

using u128 = unsigned __int128;
RFOM_FORCEINLINE u128 q(const v128& v) { u128 r; std::memcpy(&r, &v, 16); return r; }
RFOM_FORCEINLINE v128 vq(u128 x) { v128 r; std::memcpy(&r, &x, 16); return r; }

// --- Local store ---------------------------------------------------------------------------------
RFOM_FORCEINLINE m128i bswap128(m128i x) {
    return _mm_shuffle_epi8(x, _mm_setr_epi8(15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0));
}
// Per compiled function (rfom-spurecomp): the instructions its blocks entered since the last flush, added to
// c.executed on every return and before anything that reads the count (channel operations, stops, calls, an active
// DMA-interrupt hold), so c.executed is exact wherever it is looked at and blocks keep their count in a register.
struct ExecCount {
    SPUContext& c;
    u32 n = 0;
    RFOM_FORCEINLINE void flush() { c.executed += n; n = 0; }
    RFOM_FORCEINLINE ~ExecCount() { c.executed += n; }
};

RFOM_FORCEINLINE v128 lq(const SPUContext& c, u32 a) {
    return V(bswap128(_mm_loadu_si128(reinterpret_cast<const m128i*>(c.ls + (a & 0x3FFF0)))));
}
RFOM_FORCEINLINE void stq(SPUContext& c, u32 a, const v128& v) {
    a &= 0x3FFF0;
    _mm_storeu_si128(reinterpret_cast<m128i*>(c.ls + a), bswap128(I(v)));
    if (RFOM_UNLIKELY(c.code_lines[a >> 7] & 3)) code_written_at(c, a, 16);  // (not bit 2: failures)
}
// Immediates of masked words (MaskedWord), read from the instruction in LS at run time
RFOM_FORCEINLINE u32 ls_word(const SPUContext& c, u32 pc) { return read_be32(c.ls + pc); }
RFOM_FORCEINLINE u32 imm_i18(u32 w) { return (w >> 7) & 0x3FFFF; }                            // ila
RFOM_FORCEINLINE u32 imm_abs16(u32 w) { return (u32(s32(w << 9) >> 16) << 2) & 0x3FFF0; }   // lqa / stqa address

// cbd/chd/cwd/cdd (+ x forms): insertion control for a size-byte element at addr. One table
// row per (size, offset), in the host byte order (logical byte k = host byte 15 - k): a load
// instead of the byte loop (2026-10-27: cwd / cwx were hot lines in R2's job code).
struct InsertionTable {
    alignas(16) u8 row[64][16];
    constexpr InsertionTable() : row{} {
        for (u32 si = 0; si < 4; si++) {
            const u32 size = 1u << si;
            for (u32 t = 0; t < 16; t++) {
                u8 logical[16] = {};
                for (u32 k = 0; k < 16; k++) logical[k] = u8(0x10 + k);
                const u32 at = t & (16 - size) & 0xF;
                for (u32 k = 0; k < size; k++) logical[at + k] = u8((size == 1 ? 3 : size == 2 ? 2 : 0) + k);
                for (u32 j = 0; j < 16; j++) row[si * 16 + t][j] = logical[15 - j];
            }
        }
    }
};
inline constexpr InsertionTable kInsertion{};
RFOM_FORCEINLINE v128 insertion(u32 addr, u32 size) {
    const u32 si = size == 1 ? 0 : size == 2 ? 1 : size == 4 ? 2 : 3;
    return V(_mm_load_si128(reinterpret_cast<const m128i*>(kInsertion.row[si * 16 + (addr & 0xF)])));
}

// --- Integer -------------------------------------------------------------------------------------
RFOM_FORCEINLINE v128 a(const v128& x, const v128& y) { return V(_mm_add_epi32(I(x), I(y))); }
RFOM_FORCEINLINE v128 ah(const v128& x, const v128& y) { return V(_mm_add_epi16(I(x), I(y))); }
RFOM_FORCEINLINE v128 sf(const v128& x, const v128& y) { return V(_mm_sub_epi32(I(y), I(x))); }
RFOM_FORCEINLINE v128 sfh(const v128& x, const v128& y) { return V(_mm_sub_epi16(I(y), I(x))); }
RFOM_FORCEINLINE m128i one32() { return _mm_set1_epi32(1); }
RFOM_FORCEINLINE v128 addx(const v128& x, const v128& y, const v128& t) {
    return V(_mm_add_epi32(_mm_add_epi32(I(x), I(y)), _mm_and_si128(I(t), one32())));
}
RFOM_FORCEINLINE v128 sfx(const v128& x, const v128& y, const v128& t) {
    m128i nx = _mm_xor_si128(I(x), _mm_set1_epi32(-1));
    return V(_mm_add_epi32(_mm_add_epi32(I(y), nx), _mm_and_si128(I(t), one32())));
}
// carry out of x + y + cin (cin 0/1): majority of the top bits
RFOM_FORCEINLINE m128i carry32(m128i x, m128i y, m128i cin) {
    m128i s = _mm_add_epi32(_mm_add_epi32(x, y), cin);
    m128i m = _mm_or_si128(_mm_and_si128(x, y), _mm_andnot_si128(s, _mm_or_si128(x, y)));
    return _mm_srli_epi32(m, 31);
}
RFOM_FORCEINLINE v128 cg(const v128& x, const v128& y) { return V(carry32(I(x), I(y), _mm_setzero_si128())); }
RFOM_FORCEINLINE v128 cgx(const v128& x, const v128& y, const v128& t) {
    return V(carry32(I(x), I(y), _mm_and_si128(I(t), one32())));
}
RFOM_FORCEINLINE m128i gtu32(m128i x, m128i y) {
    const m128i s = _mm_set1_epi32(int(0x80000000));
    return _mm_cmpgt_epi32(_mm_xor_si128(x, s), _mm_xor_si128(y, s));
}
RFOM_FORCEINLINE m128i gtu16(m128i x, m128i y) {
    const m128i s = _mm_set1_epi16(short(0x8000));
    return _mm_cmpgt_epi16(_mm_xor_si128(x, s), _mm_xor_si128(y, s));
}
RFOM_FORCEINLINE m128i gtu8(m128i x, m128i y) {
    const m128i s = _mm_set1_epi8(char(0x80));
    return _mm_cmpgt_epi8(_mm_xor_si128(x, s), _mm_xor_si128(y, s));
}
// bg: 1 where y >= x (no borrow of y - x)
RFOM_FORCEINLINE v128 bg(const v128& x, const v128& y) { return V(_mm_andnot_si128(gtu32(I(x), I(y)), one32())); }
RFOM_FORCEINLINE v128 bgx(const v128& x, const v128& y, const v128& t) {
    m128i ge = _mm_andnot_si128(gtu32(I(x), I(y)), one32());
    m128i gt = _mm_and_si128(gtu32(I(y), I(x)), one32());
    m128i c = _mm_cmpeq_epi32(_mm_and_si128(I(t), one32()), one32());
    return V(_mm_blendv_epi8(gt, ge, c));
}
RFOM_FORCEINLINE m128i sx16(m128i x) { return _mm_srai_epi32(_mm_slli_epi32(x, 16), 16); }
RFOM_FORCEINLINE m128i lo16(m128i x) { return _mm_and_si128(x, _mm_set1_epi32(0xFFFF)); }
RFOM_FORCEINLINE v128 mpy(const v128& x, const v128& y) { return V(_mm_mullo_epi32(sx16(I(x)), sx16(I(y)))); }
RFOM_FORCEINLINE v128 mpyu(const v128& x, const v128& y) { return V(_mm_mullo_epi32(lo16(I(x)), lo16(I(y)))); }
RFOM_FORCEINLINE v128 mpyh(const v128& x, const v128& y) {
    return V(_mm_slli_epi32(_mm_mullo_epi32(_mm_srli_epi32(I(x), 16), lo16(I(y))), 16));
}
RFOM_FORCEINLINE v128 mpys(const v128& x, const v128& y) { return V(_mm_srai_epi32(_mm_mullo_epi32(sx16(I(x)), sx16(I(y))), 16)); }
RFOM_FORCEINLINE v128 mpyhh(const v128& x, const v128& y) {
    return V(_mm_mullo_epi32(_mm_srai_epi32(I(x), 16), _mm_srai_epi32(I(y), 16)));
}
RFOM_FORCEINLINE v128 mpyhhu(const v128& x, const v128& y) {
    return V(_mm_mullo_epi32(_mm_srli_epi32(I(x), 16), _mm_srli_epi32(I(y), 16)));
}
RFOM_FORCEINLINE v128 mpyhha(const v128& x, const v128& y, const v128& t) { return V(_mm_add_epi32(I(t), I(mpyhh(x, y)))); }
RFOM_FORCEINLINE v128 mpyhhau(const v128& x, const v128& y, const v128& t) { return V(_mm_add_epi32(I(t), I(mpyhhu(x, y)))); }
RFOM_FORCEINLINE v128 mpyi(const v128& x, s32 v) { return V(_mm_mullo_epi32(sx16(I(x)), _mm_set1_epi32(v))); }
RFOM_FORCEINLINE v128 mpyui(const v128& x, u32 v) { return V(_mm_mullo_epi32(lo16(I(x)), _mm_set1_epi32(int(v)))); }
RFOM_FORCEINLINE v128 mpya(const v128& x, const v128& y, const v128& z) { return V(_mm_add_epi32(I(mpy(x, y)), I(z))); }
RFOM_FORCEINLINE v128 clz(const v128& x) {
    v128 r;
    for (int k = 0; k < 4; k++) r.w[k] = u32(std::countl_zero(x.w[k]));
    return r;
}
RFOM_FORCEINLINE v128 cntb(const v128& x) {
    const m128i lut = _mm_setr_epi8(0, 1, 1, 2, 1, 2, 2, 3, 1, 2, 2, 3, 2, 3, 3, 4);
    const m128i m = _mm_set1_epi8(0x0F);
    m128i lo = _mm_shuffle_epi8(lut, _mm_and_si128(I(x), m));
    m128i hi = _mm_shuffle_epi8(lut, _mm_and_si128(_mm_srli_epi16(I(x), 4), m));
    return V(_mm_add_epi8(lo, hi));
}
RFOM_FORCEINLINE v128 avgb(const v128& x, const v128& y) { return V(_mm_avg_epu8(I(x), I(y))); }
RFOM_FORCEINLINE v128 absdb(const v128& x, const v128& y) {
    return V(_mm_sub_epi8(_mm_max_epu8(I(x), I(y)), _mm_min_epu8(I(x), I(y))));
}
RFOM_FORCEINLINE v128 sumb(const v128& x, const v128& y) {
    v128 r;
    for (int k = 0; k < 4; k++) {
        u32 sa = 0, sb = 0;
        for (int j = 0; j < 4; j++) { sa += x.b[4 * k + j]; sb += y.b[4 * k + j]; }
        r.w[k] = (sb << 16) | sa;
    }
    return r;
}
RFOM_FORCEINLINE v128 xsbh(const v128& x) { return V(_mm_srai_epi16(_mm_slli_epi16(I(x), 8), 8)); }
RFOM_FORCEINLINE v128 xshw(const v128& x) { return V(sx16(I(x))); }
RFOM_FORCEINLINE v128 xswd(const v128& x) {
    v128 r;
    for (int k = 0; k < 2; k++) r.d[k] = u64(s64(s32(u32(x.d[k]))));
    return r;
}
RFOM_FORCEINLINE v128 fsmb(u32 v) {
    v128 r;
    for (int j = 0; j < 16; j++) r.b[j] = (v >> j) & 1 ? 0xFF : 0;
    return r;
}
RFOM_FORCEINLINE v128 fsmh(u32 v) {
    v128 r;
    for (int j = 0; j < 8; j++) r.h[j] = (v >> j) & 1 ? 0xFFFF : 0;
    return r;
}
RFOM_FORCEINLINE v128 fsm(u32 v) {
    v128 r;
    for (int j = 0; j < 4; j++) r.w[j] = (v >> j) & 1 ? 0xFFFFFFFF : 0;
    return r;
}
RFOM_FORCEINLINE v128 gbb(const v128& x) { return pref(u32(_mm_movemask_epi8(_mm_slli_epi16(I(x), 7))) & 0xFFFF); }
RFOM_FORCEINLINE v128 gbh(const v128& x) {
    u32 v = 0;
    for (int j = 0; j < 8; j++) v |= u32(x.h[j] & 1) << j;
    return pref(v);
}
RFOM_FORCEINLINE v128 gb(const v128& x) { return pref(u32(_mm_movemask_ps(_mm_castsi128_ps(_mm_slli_epi32(I(x), 31))))); }

// --- Logical -------------------------------------------------------------------------------------
RFOM_FORCEINLINE v128 and_(const v128& x, const v128& y) { return V(_mm_and_si128(I(x), I(y))); }
RFOM_FORCEINLINE v128 andc(const v128& x, const v128& y) { return V(_mm_andnot_si128(I(y), I(x))); }
RFOM_FORCEINLINE v128 or_(const v128& x, const v128& y) { return V(_mm_or_si128(I(x), I(y))); }
RFOM_FORCEINLINE m128i ones() { return _mm_set1_epi32(-1); }
RFOM_FORCEINLINE v128 orc(const v128& x, const v128& y) { return V(_mm_or_si128(I(x), _mm_xor_si128(I(y), ones()))); }
RFOM_FORCEINLINE v128 xor_(const v128& x, const v128& y) { return V(_mm_xor_si128(I(x), I(y))); }
RFOM_FORCEINLINE v128 nand(const v128& x, const v128& y) { return V(_mm_xor_si128(_mm_and_si128(I(x), I(y)), ones())); }
RFOM_FORCEINLINE v128 nor(const v128& x, const v128& y) { return V(_mm_xor_si128(_mm_or_si128(I(x), I(y)), ones())); }
RFOM_FORCEINLINE v128 eqv(const v128& x, const v128& y) { return V(_mm_xor_si128(_mm_xor_si128(I(x), I(y)), ones())); }
RFOM_FORCEINLINE v128 andv(const v128& x, const v128& k) { return and_(x, k); }  // immediates as splats
RFOM_FORCEINLINE v128 orv(const v128& x, const v128& k) { return or_(x, k); }
RFOM_FORCEINLINE v128 xorv(const v128& x, const v128& k) { return xor_(x, k); }
RFOM_FORCEINLINE v128 orx(const v128& x) { return pref(x.w[0] | x.w[1] | x.w[2] | x.w[3]); }
RFOM_FORCEINLINE v128 selb(const v128& x, const v128& y, const v128& m) {  // bitwise select
    return V(_mm_or_si128(_mm_andnot_si128(I(m), I(x)), _mm_and_si128(I(y), I(m))));
}
RFOM_FORCEINLINE v128 shufb(const v128& x, const v128& y, const v128& cc) {
    const m128i c = I(cc);
    const m128i idx = _mm_xor_si128(_mm_and_si128(c, _mm_set1_epi8(0x0F)), _mm_set1_epi8(0x0F));
    const m128i from_b = _mm_cmpeq_epi8(_mm_and_si128(c, _mm_set1_epi8(0x10)), _mm_set1_epi8(0x10));
    m128i r = _mm_blendv_epi8(_mm_shuffle_epi8(I(x), idx), _mm_shuffle_epi8(I(y), idx), from_b);
    if (RFOM_LIKELY(_mm_movemask_epi8(c) == 0)) return V(r);  // no 1xxxxxxx control byte (the usual case)
    // controls 10xxxxxx -> 0x00, 110xxxxx -> 0xFF, 111xxxxx -> 0x80
    const m128i e0 = _mm_cmpeq_epi8(_mm_and_si128(c, _mm_set1_epi8(char(0xE0))), _mm_set1_epi8(char(0xE0)));
    const m128i c0 = _mm_cmpeq_epi8(_mm_and_si128(c, _mm_set1_epi8(char(0xC0))), _mm_set1_epi8(char(0xC0)));
    const m128i special = _mm_and_si128(c0, _mm_xor_si128(ones(), _mm_and_si128(e0, _mm_set1_epi8(0x7F))));
    return V(_mm_blendv_epi8(r, special, c));
}
// shufb with both sources the same register
RFOM_FORCEINLINE v128 shufb1(const v128& x, const v128& cc) {
    const m128i c = I(cc);
    const m128i r = _mm_shuffle_epi8(I(x), _mm_xor_si128(_mm_and_si128(c, _mm_set1_epi8(0x0F)), _mm_set1_epi8(0x0F)));
    if (RFOM_LIKELY(_mm_movemask_epi8(c) == 0)) return V(r);
    const m128i e0 = _mm_cmpeq_epi8(_mm_and_si128(c, _mm_set1_epi8(char(0xE0))), _mm_set1_epi8(char(0xE0)));
    const m128i c0 = _mm_cmpeq_epi8(_mm_and_si128(c, _mm_set1_epi8(char(0xC0))), _mm_set1_epi8(char(0xC0)));
    const m128i special = _mm_and_si128(c0, _mm_xor_si128(ones(), _mm_and_si128(e0, _mm_set1_epi8(0x7F))));
    return V(_mm_blendv_epi8(r, special, c));
}

// --- Element shifts / rotates ---------------------------------------------------------------------
RFOM_FORCEINLINE v128 shlh(const v128& x, const v128& y) {
    v128 r;
    for (int k = 0; k < 8; k++) { u32 s = y.h[k] & 0x1F; r.h[k] = s > 15 ? 0 : u16(x.h[k] << s); }
    return r;
}
RFOM_FORCEINLINE v128 shl(const v128& x, const v128& y) { return V(_mm_sllv_epi32(I(x), _mm_and_si128(I(y), _mm_set1_epi32(0x3F)))); }
RFOM_FORCEINLINE v128 roth(const v128& x, const v128& y) {
    v128 r;
    for (int k = 0; k < 8; k++) { u32 s = y.h[k] & 0xF; r.h[k] = u16((x.h[k] << s) | (x.h[k] >> ((16 - s) & 15))); }
    return r;
}
RFOM_FORCEINLINE v128 rot(const v128& x, const v128& y) {
    m128i s = _mm_and_si128(I(y), _mm_set1_epi32(0x1F));
    return V(_mm_or_si128(_mm_sllv_epi32(I(x), s), _mm_srlv_epi32(I(x), _mm_sub_epi32(_mm_set1_epi32(32), s))));
}
RFOM_FORCEINLINE v128 rothm(const v128& x, const v128& y) {
    v128 r;
    for (int k = 0; k < 8; k++) { u32 s = (0u - y.h[k]) & 0x1F; r.h[k] = s > 15 ? 0 : u16(x.h[k] >> s); }
    return r;
}
RFOM_FORCEINLINE v128 rotm(const v128& x, const v128& y) {
    return V(_mm_srlv_epi32(I(x), _mm_and_si128(_mm_sub_epi32(_mm_setzero_si128(), I(y)), _mm_set1_epi32(0x3F))));
}
RFOM_FORCEINLINE v128 rotmah(const v128& x, const v128& y) {
    v128 r;
    for (int k = 0; k < 8; k++) { u32 s = (0u - y.h[k]) & 0x1F; r.h[k] = u16(s16(x.h[k]) >> (s > 15 ? 15 : s)); }
    return r;
}
RFOM_FORCEINLINE v128 rotma(const v128& x, const v128& y) {
    m128i s = _mm_and_si128(_mm_sub_epi32(_mm_setzero_si128(), I(y)), _mm_set1_epi32(0x3F));
    return V(_mm_srav_epi32(I(x), _mm_min_epu32(s, _mm_set1_epi32(31))));
}
// immediate forms: the generator folds the count (all are in range)
template <int S> RFOM_FORCEINLINE v128 shli_w(const v128& x) { return S > 31 ? v128{} : V(_mm_slli_epi32(I(x), S & 31)); }
template <int S> RFOM_FORCEINLINE v128 shli_h(const v128& x) { return S > 15 ? v128{} : V(_mm_slli_epi16(I(x), S & 15)); }
template <int S> RFOM_FORCEINLINE v128 srli_w(const v128& x) { return S > 31 ? v128{} : V(_mm_srli_epi32(I(x), S & 31)); }
template <int S> RFOM_FORCEINLINE v128 srli_h(const v128& x) { return S > 15 ? v128{} : V(_mm_srli_epi16(I(x), S & 15)); }
template <int S> RFOM_FORCEINLINE v128 srai_w(const v128& x) { return V(_mm_srai_epi32(I(x), S > 31 ? 31 : S)); }
template <int S> RFOM_FORCEINLINE v128 srai_h(const v128& x) { return V(_mm_srai_epi16(I(x), S > 15 ? 15 : S)); }
template <int S> RFOM_FORCEINLINE v128 roti_w(const v128& x) {
    if constexpr ((S & 31) == 0) return x;
    else return V(_mm_or_si128(_mm_slli_epi32(I(x), S & 31), _mm_srli_epi32(I(x), 32 - (S & 31))));
}
template <int S> RFOM_FORCEINLINE v128 roti_h(const v128& x) {
    if constexpr ((S & 15) == 0) return x;
    else return V(_mm_or_si128(_mm_slli_epi16(I(x), S & 15), _mm_srli_epi16(I(x), 16 - (S & 15))));
}

// --- Quadword shifts / rotates -------------------------------------------------------------------
// Byte moves: logical byte i is host byte 15-i, so "left" (toward logical byte 0) is toward higher
// host indices: result host byte j = source host byte j - s.
RFOM_FORCEINLINE m128i iota8() { return _mm_setr_epi8(0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15); }
// (2026-11-05: a table of pshufb controls per count instead of broadcast + subtract measured no faster on the bench)
RFOM_FORCEINLINE v128 rot_bytes(const v128& x, u32 s) {  // s in 0..15
    m128i ctrl = _mm_and_si128(_mm_sub_epi8(iota8(), _mm_set1_epi8(char(s))), _mm_set1_epi8(0x0F));
    return V(_mm_shuffle_epi8(I(x), ctrl));
}
RFOM_FORCEINLINE v128 shl_bytes(const v128& x, u32 s) {  // s in 0..31, >15 gives 0
    return V(_mm_shuffle_epi8(I(x), _mm_sub_epi8(iota8(), _mm_set1_epi8(char(s)))));
}
RFOM_FORCEINLINE v128 shr_bytes(const v128& x, u32 s) {  // s in 0..31, >15 gives 0
    m128i ctrl = _mm_add_epi8(iota8(), _mm_set1_epi8(char(s)));
    ctrl = _mm_or_si128(ctrl, _mm_cmpgt_epi8(ctrl, _mm_set1_epi8(15)));
    return V(_mm_shuffle_epi8(I(x), ctrl));
}
// Bit moves of the whole quadword (0..7 bits) on the two host qwords (qword 1 = the high half of the SPU value), in the
// vector unit: the __int128 forms went through general-purpose registers (2026-11-05: ~56 rotqbi a loop pass in Heavenly
// Sword's animation decompressor). A count of 64 in _mm_sll/srl_epi64 gives 0, so s = 0 needs no special case.
RFOM_FORCEINLINE v128 shlqbi(const v128& x, u32 s) {
    const m128i v = I(x), n = _mm_cvtsi32_si128(int(s & 7)), m = _mm_cvtsi32_si128(int(64 - (s & 7)));
    return V(_mm_or_si128(_mm_sll_epi64(v, n), _mm_srl_epi64(_mm_slli_si128(v, 8), m)));
}
RFOM_FORCEINLINE v128 rotqbi(const v128& x, u32 s) {
    const m128i v = I(x), n = _mm_cvtsi32_si128(int(s & 7)), m = _mm_cvtsi32_si128(int(64 - (s & 7)));
    return V(_mm_or_si128(_mm_sll_epi64(v, n), _mm_srl_epi64(_mm_shuffle_epi32(v, 0x4E), m)));
}
RFOM_FORCEINLINE v128 rotqmbi(const v128& x, u32 s) {
    const m128i v = I(x), n = _mm_cvtsi32_si128(int(s & 7)), m = _mm_cvtsi32_si128(int(64 - (s & 7)));
    return V(_mm_or_si128(_mm_srl_epi64(v, n), _mm_sll_epi64(_mm_srli_si128(v, 8), m)));
}
RFOM_FORCEINLINE v128 shlqby(const v128& x, u32 s) { return shl_bytes(x, s & 0x1F); }
RFOM_FORCEINLINE v128 rotqby(const v128& x, u32 s) { return rot_bytes(x, s & 0xF); }
RFOM_FORCEINLINE v128 rotqmby(const v128& x, u32 s) { return shr_bytes(x, s & 0x1F); }

// --- Compares --------------------------------------------------------------------------------------
RFOM_FORCEINLINE v128 ceq(const v128& x, const v128& y) { return V(_mm_cmpeq_epi32(I(x), I(y))); }
RFOM_FORCEINLINE v128 ceqh(const v128& x, const v128& y) { return V(_mm_cmpeq_epi16(I(x), I(y))); }
RFOM_FORCEINLINE v128 ceqb(const v128& x, const v128& y) { return V(_mm_cmpeq_epi8(I(x), I(y))); }
RFOM_FORCEINLINE v128 cgt(const v128& x, const v128& y) { return V(_mm_cmpgt_epi32(I(x), I(y))); }
RFOM_FORCEINLINE v128 cgth(const v128& x, const v128& y) { return V(_mm_cmpgt_epi16(I(x), I(y))); }
RFOM_FORCEINLINE v128 cgtb(const v128& x, const v128& y) { return V(_mm_cmpgt_epi8(I(x), I(y))); }
RFOM_FORCEINLINE v128 clgt(const v128& x, const v128& y) { return V(gtu32(I(x), I(y))); }
RFOM_FORCEINLINE v128 clgth(const v128& x, const v128& y) { return V(gtu16(I(x), I(y))); }
RFOM_FORCEINLINE v128 clgtb(const v128& x, const v128& y) { return V(gtu8(I(x), I(y))); }

// --- Single precision (MXCSR: round toward zero, FTZ, DAZ, set by the dispatcher) ------------------
// Host results with exponent 255 (Inf/NaN) are redone per lane with the SPU's extended range
// (spu_xfloat.hpp); the check is one compare + movemask on the result.
// The lane fix-ups run out of line (spu_xfix.cpp, 2026-11-05): inlined, the four lanes of double-precision code behind
// every float instruction were most of the generated code (118 MB of x86 for 355 k SPU instructions), cold but spread
// through the hot code. op: XfOp below.
enum XfOp : int { kXfAdd, kXfSub, kXfMul, kXfMadd, kXfMsub, kXfNmsub };
// preserve_most: the call clobbers no general-purpose register, so the hot path keeps its pointers and counters in
// registers around it. Not preserve_all (2026-11-05 .. 2026-11-10): with clang 22 on Win64 the caller of a preserve_all
// function takes whole ymm registers as preserved while the callee saves and restores only their xmm halves (VEX
// moves: the upper halves come back zero). A 256-bit constant the compiler kept in a register across a fix-up (the
// conversions' scale, _mm256_set1_pd) lost its upper lanes: SPU words 0 and 1 of every later cuflt / csflt / cflts /
// cfltu of that call were 0 (Killzone 2's lockstep differences, 1 call in 10,000: a fix-up needs a lane with
// exponent 255 first). gamedata\discovery\abi_test reproduces it in 30 lines: 64 64 0 0.
#define RFOM_XF_COLD RFOM_NOINLINE __attribute__((preserve_most))  // (C linkage below: MSVC mangling has no name for it)
// (__m128 in and out, in registers: a v128 return came back through memory and the two paths met in a stack slot,
// a store + reload on every float op of the hot path; 2026-11-05: HS's cloth kernel ran 1.85x slower that way)
extern "C" RFOM_XF_COLD m128 rfom_spu_xf_fix(m128 r, const v128& x, const v128& y, const v128& z, int op);
#define RFOM_XF_FIX(expr, op, z)                                              \
    m128 h = (expr);                                                          \
    if (RFOM_UNLIKELY(xf::special4(h))) h = rfom_spu_xf_fix(h, x, y, z, op); \
    return V(h);
RFOM_FORCEINLINE v128 fa(const v128& x, const v128& y) { RFOM_XF_FIX(_mm_add_ps(F(x), F(y)), kXfAdd, y) }
RFOM_FORCEINLINE v128 fs(const v128& x, const v128& y) { RFOM_XF_FIX(_mm_sub_ps(F(x), F(y)), kXfSub, y) }
RFOM_FORCEINLINE v128 fm(const v128& x, const v128& y) { RFOM_XF_FIX(_mm_mul_ps(F(x), F(y)), kXfMul, y) }
RFOM_FORCEINLINE v128 fma(const v128& x, const v128& y, const v128& z) { RFOM_XF_FIX(_mm_fmadd_ps(F(x), F(y), F(z)), kXfMadd, z) }
RFOM_FORCEINLINE v128 fms(const v128& x, const v128& y, const v128& z) { RFOM_XF_FIX(_mm_fmsub_ps(F(x), F(y), F(z)), kXfMsub, z) }
// c - a*b computed as -(a*b - c), like the interpreter (the sign of an exact zero differs otherwise)
RFOM_FORCEINLINE v128 fnms(const v128& x, const v128& y, const v128& z) {
    RFOM_XF_FIX(_mm_xor_ps(_mm_fmsub_ps(F(x), F(y), F(z)), _mm_set1_ps(-0.0f)), kXfNmsub, z)
}
#undef RFOM_XF_FIX
// The same operations for rfom-spurecomp's float blocks (emit.cpp fast_block): no per-op test; xb keeps the largest
// magnitude bits seen and xf_bad(xb) says whether a lane had exponent 255 (the block then re-runs on the interpreter).
#define RFOM_XF_ACC(expr)                                                                   \
    const m128 h = (expr);                                                                  \
    xb = _mm_max_epu32(xb, _mm_and_si128(_mm_castps_si128(h), _mm_set1_epi32(0x7FFFFFFF))); \
    return V(h);
RFOM_FORCEINLINE v128 fa_acc(m128i& xb, const v128& x, const v128& y) { RFOM_XF_ACC(_mm_add_ps(F(x), F(y))) }
RFOM_FORCEINLINE v128 fs_acc(m128i& xb, const v128& x, const v128& y) { RFOM_XF_ACC(_mm_sub_ps(F(x), F(y))) }
RFOM_FORCEINLINE v128 fm_acc(m128i& xb, const v128& x, const v128& y) { RFOM_XF_ACC(_mm_mul_ps(F(x), F(y))) }
RFOM_FORCEINLINE v128 fma_acc(m128i& xb, const v128& x, const v128& y, const v128& z) { RFOM_XF_ACC(_mm_fmadd_ps(F(x), F(y), F(z))) }
RFOM_FORCEINLINE v128 fms_acc(m128i& xb, const v128& x, const v128& y, const v128& z) { RFOM_XF_ACC(_mm_fmsub_ps(F(x), F(y), F(z))) }
RFOM_FORCEINLINE v128 fnms_acc(m128i& xb, const v128& x, const v128& y, const v128& z) {
    RFOM_XF_ACC(_mm_xor_ps(_mm_fmsub_ps(F(x), F(y), F(z)), _mm_set1_ps(-0.0f)))
}
#undef RFOM_XF_ACC
RFOM_FORCEINLINE bool xf_bad(m128i xb) { return _mm_movemask_ps(_mm_castsi128_ps(_mm_cmpgt_epi32(xb, _mm_set1_epi32(0x7F7FFFFF)))) != 0; }
extern "C" RFOM_XF_COLD m128 rfom_spu_frest_special(const v128& x);    // (spu_xfix.cpp: inputs with exponent 255 in some lane)
extern "C" RFOM_XF_COLD m128 rfom_spu_frsqest_special(const v128& x);
// frest / frsqest: four lanes at once (2026-11-04: the per-lane division / square root loops were ~2 % of a SPURS
// worker in Heavenly Sword's battles); the same IEEE operations under the same MXCSR mode as the scalar form, zero
// (and, with DAZ, denormal) inputs saturate to +-FLT_MAX, inputs with exponent 255 take the extended-range lane path.
RFOM_FORCEINLINE v128 frest(const v128& x) {
    const m128 v = F(x);
    if (RFOM_UNLIKELY(xf::special4(v))) return V(rfom_spu_frest_special(x));
    const m128 sat = _mm_or_ps(_mm_and_ps(v, _mm_set1_ps(-0.0f)), _mm_set1_ps(FLT_MAX));
    return V(_mm_blendv_ps(_mm_div_ps(_mm_set1_ps(1.0f), v), sat, _mm_cmpeq_ps(v, _mm_setzero_ps())));
}
RFOM_FORCEINLINE v128 frsqest(const v128& x) {
    const m128 v = _mm_andnot_ps(_mm_set1_ps(-0.0f), F(x));
    if (RFOM_UNLIKELY(xf::special4(v))) return V(rfom_spu_frsqest_special(x));
    return V(_mm_blendv_ps(_mm_div_ps(_mm_set1_ps(1.0f), _mm_sqrt_ps(v)), _mm_set1_ps(FLT_MAX), _mm_cmpeq_ps(v, _mm_setzero_ps())));
}
// Compares on sign-magnitude integer keys: exact over the extended range, +0 == -0, denormals = 0.
RFOM_FORCEINLINE v128 fceq(const v128& x, const v128& y) { return V(_mm_cmpeq_epi32(xf::key4(I(x)), xf::key4(I(y)))); }
RFOM_FORCEINLINE v128 fcgt(const v128& x, const v128& y) { return V(_mm_cmpgt_epi32(xf::key4(I(x)), xf::key4(I(y)))); }
RFOM_FORCEINLINE v128 fcmeq(const v128& x, const v128& y) { return V(_mm_cmpeq_epi32(xf::mkey4(I(x)), xf::mkey4(I(y)))); }
RFOM_FORCEINLINE v128 fcmgt(const v128& x, const v128& y) { return V(_mm_cmpgt_epi32(xf::mkey4(I(x)), xf::mkey4(I(y)))); }
RFOM_FORCEINLINE s32 cvt_s32(f64 v) {
    if (std::isnan(v)) return 0;
    if (v >= 2147483647.0) return 0x7FFFFFFF;
    if (v <= -2147483648.0) return s32(0x80000000);
    return s32(v);
}
RFOM_FORCEINLINE u32 cvt_u32(f64 v) {
    if (std::isnan(v) || v <= 0.0) return 0;
    if (v >= 4294967295.0) return 0xFFFFFFFF;
    return u32(v);
}
// scale = 2^(173 - i8) / 2^-(155 - i8), folded by the generator.
// Four lanes at once (2026-10-27: the scalar per-lane loops were the hottest lines of R2's
// loose-attachment job). Same results as the interpreter's scalar code: SPU singles with
// exponent 0 are zero (forced, whatever DAZ says), exponent 255 is an extended-range number of
// magnitude >= 2^128 whose scaled value (>= 2^46) always saturates; everything else converts to
// double exactly, the power-of-two scale is exact, and the truncation saturates.
RFOM_FORCEINLINE m128i xf_e0_mask(m128i xi) { return _mm_cmpeq_epi32(_mm_and_si128(xi, _mm_set1_epi32(0x7F800000)), _mm_setzero_si128()); }
RFOM_FORCEINLINE m128i xf_e255_mask(m128i xi) { return _mm_cmpeq_epi32(_mm_and_si128(xi, _mm_set1_epi32(0x7F800000)), _mm_set1_epi32(0x7F800000)); }
RFOM_FORCEINLINE m128i pd_mask_lo32(__m256d m) {  // the four 64-bit lane masks as 32-bit lanes
    return _mm256_castsi256_si128(_mm256_permutevar8x32_epi32(_mm256_castpd_si256(m), _mm256_setr_epi32(0, 2, 4, 6, 1, 3, 5, 7)));
}
RFOM_FORCEINLINE v128 cflts(const v128& x, f64 scale) {
    const m128i xi = I(x), e0 = xf_e0_mask(xi), e255 = xf_e255_mask(xi);
    const __m256d d = _mm256_mul_pd(_mm256_cvtps_pd(_mm_castsi128_ps(_mm_andnot_si128(_mm_or_si128(e0, e255), xi))), _mm256_set1_pd(scale));
    m128i r = _mm256_cvttpd_epi32(d);  // out of range: 0x80000000 (right for the negative side)
    r = _mm_blendv_epi8(r, _mm_set1_epi32(0x7FFFFFFF), pd_mask_lo32(_mm256_cmp_pd(d, _mm256_set1_pd(2147483647.0), _CMP_GE_OQ)));
    const m128i sat = _mm_xor_si128(_mm_set1_epi32(0x7FFFFFFF), _mm_srai_epi32(xi, 31));  // + -> 7FFFFFFF, - -> 80000000
    r = _mm_blendv_epi8(r, sat, e255);
    return V(_mm_andnot_si128(e0, r));
}
RFOM_FORCEINLINE v128 cfltu(const v128& x, f64 scale) {
    const m128i xi = I(x), e0 = xf_e0_mask(xi), e255 = xf_e255_mask(xi);
    const __m256d d = _mm256_mul_pd(_mm256_cvtps_pd(_mm_castsi128_ps(_mm_andnot_si128(_mm_or_si128(e0, e255), xi))), _mm256_set1_pd(scale));
    const __m256d two31 = _mm256_set1_pd(2147483648.0);
    const __m256d big = _mm256_cmp_pd(d, two31, _CMP_GE_OQ);
    m128i r = _mm256_cvttpd_epi32(_mm256_sub_pd(d, _mm256_and_pd(big, two31)));
    r = _mm_xor_si128(r, _mm_and_si128(pd_mask_lo32(big), _mm_set1_epi32(int(0x80000000))));
    r = _mm_blendv_epi8(r, _mm_set1_epi32(-1), pd_mask_lo32(_mm256_cmp_pd(d, _mm256_set1_pd(4294967295.0), _CMP_GE_OQ)));
    r = _mm_andnot_si128(pd_mask_lo32(_mm256_cmp_pd(d, _mm256_setzero_pd(), _CMP_LE_OQ)), r);  // <= 0 -> 0
    const m128i sat = _mm_andnot_si128(_mm_srai_epi32(xi, 31), _mm_set1_epi32(-1));         // + -> FFFFFFFF, - -> 0
    r = _mm_blendv_epi8(r, sat, e255);
    return V(_mm_andnot_si128(e0, r));
}
RFOM_FORCEINLINE v128 csflt(const v128& x, f64 scale) {
    return V(_mm_castps_si128(_mm256_cvtpd_ps(_mm256_mul_pd(_mm256_cvtepi32_pd(I(x)), _mm256_set1_pd(scale)))));
}
RFOM_FORCEINLINE v128 cuflt(const v128& x, f64 scale) {
    const m128i xi = I(x);
    __m256d d = _mm256_cvtepi32_pd(xi);
    const __m256d neg = _mm256_castsi256_pd(_mm256_cvtepi32_epi64(_mm_srai_epi32(xi, 31)));
    d = _mm256_add_pd(d, _mm256_and_pd(neg, _mm256_set1_pd(4294967296.0)));  // as unsigned
    return V(_mm_castps_si128(_mm256_cvtpd_ps(_mm256_mul_pd(d, _mm256_set1_pd(scale)))));
}

// --- Double precision (IEEE round to nearest with denormals, like the interpreter) -----------------
struct DoubleMode {
    u32 saved;
    DoubleMode() : saved(_mm_getcsr()) { _mm_setcsr(0x1F80); }
    ~DoubleMode() { _mm_setcsr(saved); }
};
RFOM_FORCEINLINE f64 dget(const v128& v, int k) { return std::bit_cast<f64>(v.d[k]); }
RFOM_FORCEINLINE void dset(v128& v, int k, f64 x) { v.d[k] = std::bit_cast<u64>(x); }
RFOM_FORCEINLINE f64 fma64(f64 a, f64 b, f64 c) { return _mm_cvtsd_f64(_mm_fmadd_sd(_mm_set_sd(a), _mm_set_sd(b), _mm_set_sd(c))); }
inline v128 fesd(const v128& x) { DoubleMode m; v128 r; dset(r, 1, f64(x.f[3])); dset(r, 0, f64(x.f[1])); return r; }
inline v128 frds(const v128& x) { DoubleMode m; v128 r{}; r.f[3] = f32(dget(x, 1)); r.f[1] = f32(dget(x, 0)); return r; }
inline v128 dfa(const v128& x, const v128& y) { DoubleMode m; v128 r; for (int k = 0; k < 2; k++) dset(r, k, dget(x, k) + dget(y, k)); return r; }
inline v128 dfs(const v128& x, const v128& y) { DoubleMode m; v128 r; for (int k = 0; k < 2; k++) dset(r, k, dget(x, k) - dget(y, k)); return r; }
inline v128 dfm(const v128& x, const v128& y) { DoubleMode m; v128 r; for (int k = 0; k < 2; k++) dset(r, k, dget(x, k) * dget(y, k)); return r; }
inline v128 dfma(const v128& x, const v128& y, const v128& t) { DoubleMode m; v128 r; for (int k = 0; k < 2; k++) dset(r, k, fma64(dget(x, k), dget(y, k), dget(t, k))); return r; }
inline v128 dfms(const v128& x, const v128& y, const v128& t) { DoubleMode m; v128 r; for (int k = 0; k < 2; k++) dset(r, k, fma64(dget(x, k), dget(y, k), -dget(t, k))); return r; }
inline v128 dfnms(const v128& x, const v128& y, const v128& t) { DoubleMode m; v128 r; for (int k = 0; k < 2; k++) dset(r, k, -fma64(dget(x, k), dget(y, k), -dget(t, k))); return r; }
inline v128 dfnma(const v128& x, const v128& y, const v128& t) { DoubleMode m; v128 r; for (int k = 0; k < 2; k++) dset(r, k, -fma64(dget(x, k), dget(y, k), dget(t, k))); return r; }
inline v128 dfceq(const v128& x, const v128& y) { DoubleMode m; v128 r; for (int k = 0; k < 2; k++) r.d[k] = dget(x, k) == dget(y, k) ? ~0ull : 0; return r; }
inline v128 dfcgt(const v128& x, const v128& y) { DoubleMode m; v128 r; for (int k = 0; k < 2; k++) r.d[k] = dget(x, k) > dget(y, k) ? ~0ull : 0; return r; }
inline v128 dfcmeq(const v128& x, const v128& y) { DoubleMode m; v128 r; for (int k = 0; k < 2; k++) r.d[k] = std::fabs(dget(x, k)) == std::fabs(dget(y, k)) ? ~0ull : 0; return r; }
inline v128 dfcmgt(const v128& x, const v128& y) { DoubleMode m; v128 r; for (int k = 0; k < 2; k++) r.d[k] = std::fabs(dget(x, k)) > std::fabs(dget(y, k)) ? ~0ull : 0; return r; }
inline v128 dftsv(const v128& x, u32 m) {
    v128 r;
    for (int k = 0; k < 2; k++) {
        f64 v = dget(x, k);
        bool neg = std::signbit(v), hit = false;
        if (std::isnan(v)) hit = m & 0x40;
        else if (std::isinf(v)) hit = m & (neg ? 0x10 : 0x20);
        else if (v == 0.0) hit = m & (neg ? 0x04 : 0x08);
        else if (std::fpclassify(v) == FP_SUBNORMAL) hit = m & (neg ? 0x01 : 0x02);
        r.d[k] = hit ? ~0ull : 0;
    }
    return r;
}

// --- Control helpers -------------------------------------------------------------------------------
RFOM_FORCEINLINE bool should_yield(const SPUContext& c) { return c.stop_request.load(std::memory_order_relaxed); }
// Same rule as the interpreter: DMA-completion events (EV_TG, EV_SN) wait out the DMA latency hold
// that an MFC command starts (SPUContext::dma_hold_until).
RFOM_FORCEINLINE bool interrupt_pending(SPUContext& c) {
    if (!c.int_enabled) return false;
    u32 p = c.event_stat & c.event_mask;
    if (RFOM_UNLIKELY(c.dma_hold_until != 0)) {
        if (c.executed >= c.dma_hold_until) c.dma_hold_until = 0;
        else p &= ~u32(EV_TG | EV_SN);
    }
    return p != 0;
}
// Takes the pending interrupt: the handler at LS 0 runs next, iret returns to `resume`.
RFOM_FORCEINLINE u32 take_interrupt(SPUContext& c, u32 resume) {
    c.srr0 = resume;
    c.pc = 0;
    c.int_enabled = false;
    c.interrupts_taken++;
    return 0;
}

} // namespace rc
} // namespace rfom::spu
