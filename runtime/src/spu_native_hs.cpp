// Native kernels for Heavenly Sword's hottest SPU job code (2026-11-05; spu_recomp.hpp g_native_on). rfom-spurecomp
// (--natives tools/spurecomp/native_BCES00078.txt) calls one instead of its compiled function once every block of that
// function verified against the LS bytes (the patch's code check) and no DMA-interrupt hold is active. Each kernel
// computes the SPU code's LS stores, $3, return address and instruction count exactly: vector values with the same rc::
// helpers on the same lanes in the same order (so float results are bit-identical under the SPU MXCSR), addresses and
// loop control as scalars. Volatile registers other than $3 are not reproduced: every call site named below reads
// only $3 (or nothing) after the call before writing them. Verified with rfom.exe --spu-bench (RFOM_SPU_FN_SNAP
// snapshots) and in-game lockstep.
#include <rfom/spu_recomp.hpp>

namespace rfom::spu::native {

namespace {

// rotqby(lq(a), s).w[3]: the word an lqd + rotqby pair leaves in the preferred slot (wraps inside the quadword)
RFOM_FORCEINLINE u32 rot_word(const SPUContext& c, u32 a, u32 s) {
    const u8* q = c.ls + (a & 0x3FFF0);
    s &= 15;
    if (RFOM_LIKELY(s <= 12)) return read_be32(q + s);
    return u32(q[s]) << 24 | u32(q[(s + 1) & 15]) << 16 | u32(q[(s + 2) & 15]) << 8 | q[(s + 3) & 15];
}
// halfword add of 1 to both halves of a word (ahi $r, $r, 1 on the preferred word)
RFOM_FORCEINLINE u32 ahi1(u32 w) { return ((w + 0x10000u) & 0xFFFF0000u) | ((w + 1) & 0xFFFFu); }
// shufb x, x, splat(k) with k the immediate of an ila: logical word 0 to all words when k is 0x00010203
RFOM_FORCEINLINE v128 splat_w0(const v128& x, const v128& k, bool fast) {
    return fast ? rc::V(_mm_shuffle_epi32(rc::I(x), 0xFF)) : rc::shufb(x, x, k);
}

}  // namespace

// spu_r04138_9EDBBDDA: job program EA 0x100DF380 (LS 0x4000, 0x1990 bytes), called from LS 05064 (reads only $3 after
// it). A distance-constraint pass over particle pairs (struct $3, positions $4, 16 bytes each):
//   struct+252 / +260: self-relative pointers to the inverse masses (f32 per particle) and the constraints (u16 a, u16 b,
//   f32 rest); +256: u16 constraint count; +24: stiffness; then a copy pass (struct+280 / +288 self-relative source and
//   index pairs, +284 u16 count) copying position quads by index.
// Returns in $3 the largest |length - rest * stiffness| of the pass (per lane, as the SPU code keeps it).
u32 hs_r04138(SPUContext& c) {
    const u32 d = c.reloc;
    v128* const R = c.gpr;
    const u32 s14 = R[3].w[3], p15 = R[4].w[3];
    // the code's ila immediates (masked words: read from the LS like the compiled code)
    const u32 m8 = rc::imm_i18(rc::ls_word(c, (0x041C0u + d) & 0x3FFFCu));
    const u32 m18 = rc::imm_i18(rc::ls_word(c, (0x0424Cu + d) & 0x3FFFCu));
    const v128 k19 = rc::splat(rc::imm_i18(rc::ls_word(c, (0x0425Cu + d) & 0x3FFFCu)));
    const bool k19_fast = k19.w[3] == 0x00010203u;
    u64 n = 14;
    const u32 a2 = s14 + 252, a5 = s14 + 260;
    const u32 p16 = rot_word(c, a2, a2) + a2, p17 = rot_word(c, a5, a5) + a5;
    v128 r22 = rc::splat(0);
    if (rot_word(c, s14 + 256, 14) & 0xFFFF) {  // brhnz on the halfword at struct + 256
        n += 12;
        const v128 r24 = rc::splat(0x3F800001u), r28 = rc::splat(0x3F000000u), r27 = rc::splat(0), sign = rc::splat(0x80000000u);
        u32 w21 = 0, i20 = 0;
        for (;;) {
            n += 85;
            const u32 rec = p17 + (i20 << 3);
            const v128 r9 = rc::rotqby(rc::lq(c, s14 + 24), 24);
            w21 = ahi1(w21);
            i20 = w21 & m18;
            const u32 ia = rot_word(c, rec, rec + 14) & m18, ib = rot_word(c, rec + 2, rec + 16) & m18;
            const v128 rest = rc::rotqby(rc::lq(c, rec + 4), rec + 4);
            const u32 qa = p15 + (ia << 4), qb = p15 + (ib << 4);
            const v128 pa = rc::lq(c, qa), pb = rc::lq(c, qb);
            const u32 wa_at = (ia << 2) + p16, wb_at = (ib << 2) + p16;
            const v128 wb = rc::rotqby(rc::lq(c, wb_at), wb_at), wa = rc::rotqby(rc::lq(c, wa_at), wa_at);
            v128 r7 = rc::fs(pb, pa);
            v128 r3 = rc::fm(r7, r7);
            v128 r4 = rc::rot_bytes(r7, 4);
            const v128 r11 = rc::fa(wa, wb);
            r4 = rc::fma(r4, r4, r3);
            v128 r29 = rc::frest(r11);
            v128 r2 = rc::rot_bytes(r4, 8);
            r2 = rc::fa(r2, r4);
            r3 = rc::frsqest(r2);
            r2 = rc::fm(r3, r2);
            r4 = rc::fm(r2, r28);
            r3 = rc::fnms(r3, r2, r24);
            r3 = rc::fma(r3, r4, r2);
            v128 r8 = rc::fnms(rest, r9, r3);
            r3 = splat_w0(r3, k19, k19_fast);
            r2 = rc::frest(r3);
            v128 r5 = rc::fm(wa, r8);
            v128 r6 = rc::fm(wb, r8);
            const v128 neg = rc::xor_(r8, sign);
            r4 = rc::fcgt(r27, r8);
            v128 r30 = rc::fm(r5, r29);
            r8 = rc::selb(r8, neg, r4);
            r3 = rc::fnms(r3, r2, r24);
            r4 = rc::fcgt(r8, r22);
            r5 = rc::fnms(r30, r11, r5);
            r22 = rc::selb(r22, r8, r4);
            r3 = rc::fma(r3, r2, r2);
            r5 = rc::fma(r5, r29, r30);
            r29 = rc::frest(r11);
            r7 = rc::fm(r7, r3);
            r5 = splat_w0(r5, k19, k19_fast);
            r5 = rc::fma(r7, r5, pa);
            r30 = rc::fm(r6, r29);
            rc::stq(c, qa, r5);
            r6 = rc::fnms(r30, r11, r6);
            r2 = rc::lq(c, qb);
            r6 = rc::fma(r6, r29, r30);
            r6 = splat_w0(r6, k19, k19_fast);
            r7 = rc::fnms(r7, r6, r2);
            rc::stq(c, qb, r7);
            if (!((rot_word(c, s14 + 256, 14) & m18) > i20)) break;
        }
        n += 1;
    }
    // copy pass (LS 04170)
    n += 16;
    const u32 a4 = s14 + 280, a7 = s14 + 288;
    const u32 p13 = rot_word(c, a4, a4) + a4, p7 = rot_word(c, a7, 0) + a7;
    if (rot_word(c, s14 + 0x11C, 0x11C + 14) & 0xFFFF) {
        n += 6;
        u32 w10 = 0, i9 = 0;
        for (;;) {
            n += 26;
            const u32 e = p7 + (i9 << 3);
            w10 = ahi1(w10);
            i9 = w10 & m8;
            const u32 s = rot_word(c, e, e + 14) & m8, t = rot_word(c, e + 2, e + 16) & m8;
            rc::stq(c, p15 + (t << 4), rc::lq(c, p13 + (s << 4)));
            if (!((rot_word(c, s14 + 0x11C, 0x11C + 14) & m8) > i9)) break;
        }
    }
    n += 2;
    R[3] = r22;
    c.executed += n;
    c.native_calls++;
    return R[0].w[3] & 0x3FFFCu;
}

}  // namespace rfom::spu::native
