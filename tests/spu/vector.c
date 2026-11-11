// SPU vector instructions through the C intrinsics, compared with a plain-C
// model of the documented semantics (big-endian element numbering). Runs
// natively in the SPU single-precision mode (round toward zero).
#include "test.h"
#if defined(__SPU__)
#include <spu_intrinsics.h>
#endif

typedef struct { u32 w[4]; } V;  // element 0 = preferred slot

static V rv(void) { V v; for (int i = 0; i < 4; i++) v.w[i] = rnd(); return v; }
static u8 vb(const V* v, int i) { return (u8)(v->w[i / 4] >> (24 - 8 * (i % 4))); }
static void vsetb(V* v, int i, u8 x) { u32 sh = 24 - 8 * (i % 4); v->w[i / 4] = (v->w[i / 4] & ~(0xFFu << sh)) | ((u32)x << sh); }
static u16 vh(const V* v, int i) { return (u16)(v->w[i / 2] >> (i % 2 ? 0 : 16)); }
static void vseth(V* v, int i, u16 x) { u32 sh = i % 2 ? 0 : 16; v->w[i / 2] = (v->w[i / 2] & ~(0xFFFFu << sh)) | ((u32)x << sh); }

// 128-bit helpers on {hi, lo}
typedef struct { u64 hi, lo; } Q;
static Q toq(V v) { Q q = {((u64)v.w[0] << 32) | v.w[1], ((u64)v.w[2] << 32) | v.w[3]}; return q; }
static V fromq(Q q) { V v = {{(u32)(q.hi >> 32), (u32)q.hi, (u32)(q.lo >> 32), (u32)q.lo}}; return v; }
static Q qshl(Q q, u32 n) { Q r; if (n == 0) return q; if (n >= 128) { r.hi = r.lo = 0; return r; } if (n >= 64) { r.hi = q.lo << (n - 64); r.lo = 0; return r; } r.hi = (q.hi << n) | (q.lo >> (64 - n)); r.lo = q.lo << n; return r; }
static Q qshr(Q q, u32 n) { Q r; if (n == 0) return q; if (n >= 128) { r.hi = r.lo = 0; return r; } if (n >= 64) { r.lo = q.hi >> (n - 64); r.hi = 0; return r; } r.lo = (q.lo >> n) | (q.hi << (64 - n)); r.hi = q.hi >> n; return r; }
static Q qrotl(Q q, u32 n) { n &= 127; if (!n) return q; Q a = qshl(q, n), b = qshr(q, 128 - n); a.hi |= b.hi; a.lo |= b.lo; return a; }

#define EMITV(v) do { V _t = (v); EMIT(_t.w[0]); EMIT(_t.w[1]); EMIT(_t.w[2]); EMIT(_t.w[3]); } while (0)

#if defined(__SPU__)
static vec_uint4 tov(V v) { return (vec_uint4){v.w[0], v.w[1], v.w[2], v.w[3]}; }
static V fromv(vec_uint4 x) { V v = {{spu_extract(x, 0), spu_extract(x, 1), spu_extract(x, 2), spu_extract(x, 3)}}; return v; }
#define U(x) ((vec_uint4)(x))
#define AS(t, x) ((t)(x))
#endif

unsigned test_main(unsigned* out) {
    unsigned count = 0;
    for (int it = 0; it < 48; it++) {
        V a = rv(), b = rv(), c = rv(), r;
        u32 n = rnd();
        u32 s7 = n & 0x7F;
        // random shuffle pattern: covers byte selects and the 0x80/0xC0/0xE0 constant codes
        V pat = c;
#if defined(__SPU__)
        vec_uint4 A = tov(a), B = tov(b), C = tov(c), P = tov(pat);
        EMITV(fromv(spu_add(A, B)));
        EMITV(fromv(spu_sub(A, B)));
        EMITV(fromv(spu_genc(A, B)));
        EMITV(fromv(spu_genb(A, B)));
        EMITV(fromv(spu_addx(A, B, C)));
        EMITV(fromv(spu_subx(A, B, C)));
        EMITV(fromv(U(spu_mulo(AS(vec_ushort8, A), AS(vec_ushort8, B)))));
        EMITV(fromv(U(spu_mulo(AS(vec_short8, A), AS(vec_short8, B)))));
        EMITV(fromv(U(spu_mule(AS(vec_ushort8, A), AS(vec_ushort8, B)))));
        EMITV(fromv(U(spu_mulh(AS(vec_short8, A), AS(vec_short8, B)))));
        EMITV(fromv(U(spu_mulsr(AS(vec_short8, A), AS(vec_short8, B)))));
        EMITV(fromv(U(spu_madd(AS(vec_short8, A), AS(vec_short8, B), AS(vec_int4, C)))));
        EMITV(fromv(U(spu_shuffle(A, B, AS(vec_uchar16, P)))));
        EMITV(fromv(spu_sel(A, B, C)));
        EMITV(fromv(U(spu_cmpgt(AS(vec_int4, A), AS(vec_int4, B)))));
        EMITV(fromv(U(spu_cmpgt(A, B))));
        EMITV(fromv(U(spu_cmpeq(AS(vec_ushort8, A), AS(vec_ushort8, C)))));
        EMITV(fromv(U(spu_cmpgt(AS(vec_char16, A), AS(vec_char16, B)))));
        EMITV(fromv(spu_rl(A, AS(vec_int4, B))));
        EMITV(fromv(spu_sl(A, B)));
        EMITV(fromv(spu_rlmask(A, AS(vec_int4, B))));
        EMITV(fromv(U(spu_rlmaska(AS(vec_int4, A), AS(vec_int4, B)))));
        EMITV(fromv(U(spu_sl(AS(vec_ushort8, A), AS(vec_ushort8, B)))));
        EMITV(fromv(U(spu_rlmask(AS(vec_ushort8, A), AS(vec_short8, B)))));
        EMITV(fromv(spu_slqw(A, n)));
        EMITV(fromv(spu_slqwbyte(A, n)));
        EMITV(fromv(spu_slqwbytebc(A, n)));
        EMITV(fromv(spu_rlqw(A, (int)n)));
        EMITV(fromv(spu_rlqwbyte(A, (int)n)));
        EMITV(fromv(spu_rlqwbytebc(A, (int)n)));
        EMITV(fromv(spu_rlmaskqw(A, (int)n)));
        EMITV(fromv(spu_rlmaskqwbyte(A, (int)n)));
        EMITV(fromv(spu_rlmaskqwbytebc(A, (int)n)));
        EMITV(fromv(U(spu_cntb(AS(vec_uchar16, A)))));
        EMITV(fromv(spu_cntlz(A)));
        EMITV(fromv(spu_gather(A)));
        EMITV(fromv(U(spu_gather(AS(vec_uchar16, A)))));
        EMITV(fromv(U(spu_gather(AS(vec_ushort8, A)))));
        EMITV(fromv(U(spu_maskb((unsigned short)n))));
        EMITV(fromv(U(spu_maskh((unsigned char)n))));
        EMITV(fromv(U(spu_maskw(n))));
        EMITV(fromv(U(spu_avg(AS(vec_uchar16, A), AS(vec_uchar16, B)))));
        EMITV(fromv(U(spu_absd(AS(vec_uchar16, A), AS(vec_uchar16, B)))));
        EMITV(fromv(U(spu_sumb(AS(vec_uchar16, A), AS(vec_uchar16, B)))));
        EMITV(fromv(U(spu_extend(AS(vec_char16, A)))));
        EMITV(fromv(U(spu_extend(AS(vec_short8, A)))));
        EMITV(fromv(U(spu_extend(AS(vec_int4, A)))));
        EMITV(fromv(spu_orx(A)));
        EMITV(fromv(U(spu_convts(spu_convtf(AS(vec_int4, A), 10), 3))));
        EMITV(fromv(U(spu_convtu(spu_convtf(A, 8), 5))));
        EMITV(fromv(U(spu_convtf(AS(vec_int4, A), 7))));
        EMITV(fromv(U(spu_convtf(A, 2))));
        (void)s7;
#else
        // add / sub / carry / borrow
        for (int i = 0; i < 4; i++) r.w[i] = a.w[i] + b.w[i]; EMITV(r);
        for (int i = 0; i < 4; i++) r.w[i] = a.w[i] - b.w[i]; EMITV(r);
        for (int i = 0; i < 4; i++) r.w[i] = (u32)(((u64)a.w[i] + b.w[i]) >> 32); EMITV(r);
        for (int i = 0; i < 4; i++) r.w[i] = a.w[i] >= b.w[i]; EMITV(r);
        for (int i = 0; i < 4; i++) r.w[i] = a.w[i] + b.w[i] + (c.w[i] & 1); EMITV(r);
        for (int i = 0; i < 4; i++) r.w[i] = a.w[i] + ~b.w[i] + (c.w[i] & 1); EMITV(r);
        // multiplies (odd = lower halfword of each word, even = upper)
        for (int i = 0; i < 4; i++) r.w[i] = (a.w[i] & 0xFFFF) * (b.w[i] & 0xFFFF); EMITV(r);
        for (int i = 0; i < 4; i++) r.w[i] = (u32)((s32)(s16)a.w[i] * (s32)(s16)b.w[i]); EMITV(r);
        for (int i = 0; i < 4; i++) r.w[i] = (a.w[i] >> 16) * (b.w[i] >> 16); EMITV(r);
        for (int i = 0; i < 4; i++) r.w[i] = ((a.w[i] >> 16) * (b.w[i] & 0xFFFF)) << 16; EMITV(r);
        for (int i = 0; i < 4; i++) r.w[i] = (u32)(((s32)(s16)a.w[i] * (s32)(s16)b.w[i]) >> 16); EMITV(r);
        for (int i = 0; i < 4; i++) r.w[i] = (u32)((s32)(s16)a.w[i] * (s32)(s16)b.w[i]) + c.w[i]; EMITV(r);
        // shuffle / select
        for (int k = 0; k < 16; k++) {
            u8 x = vb(&pat, k), y;
            if (x >= 0xE0) y = 0x80; else if (x >= 0xC0) y = 0xFF; else if (x >= 0x80) y = 0;
            else y = (x & 0x1F) < 16 ? vb(&a, x & 0x1F) : vb(&b, (x & 0x1F) - 16);
            vsetb(&r, k, y);
        }
        EMITV(r);
        for (int i = 0; i < 4; i++) r.w[i] = (a.w[i] & ~c.w[i]) | (b.w[i] & c.w[i]); EMITV(r);
        // compares
        for (int i = 0; i < 4; i++) r.w[i] = (s32)a.w[i] > (s32)b.w[i] ? ~0u : 0; EMITV(r);
        for (int i = 0; i < 4; i++) r.w[i] = a.w[i] > b.w[i] ? ~0u : 0; EMITV(r);
        for (int i = 0; i < 8; i++) vseth(&r, i, vh(&a, i) == vh(&c, i) ? 0xFFFF : 0); EMITV(r);
        for (int i = 0; i < 16; i++) vsetb(&r, i, (s8)vb(&a, i) > (s8)vb(&b, i) ? 0xFF : 0); EMITV(r);
        // element shifts / rotates
        for (int i = 0; i < 4; i++) { u32 s = b.w[i] & 31; r.w[i] = s ? (a.w[i] << s) | (a.w[i] >> (32 - s)) : a.w[i]; } EMITV(r);
        for (int i = 0; i < 4; i++) { u32 s = b.w[i] & 63; r.w[i] = s > 31 ? 0 : a.w[i] << s; } EMITV(r);
        for (int i = 0; i < 4; i++) { u32 s = (0u - b.w[i]) & 63; r.w[i] = s > 31 ? 0 : a.w[i] >> s; } EMITV(r);
        for (int i = 0; i < 4; i++) { u32 s = (0u - b.w[i]) & 63; r.w[i] = (u32)((s32)a.w[i] >> (s > 31 ? 31 : s)); } EMITV(r);
        for (int i = 0; i < 8; i++) { u32 s = vh(&b, i) & 31; vseth(&r, i, s > 15 ? 0 : (u16)(vh(&a, i) << s)); } EMITV(r);
        for (int i = 0; i < 8; i++) { u32 s = (0u - vh(&b, i)) & 31; vseth(&r, i, s > 15 ? 0 : (u16)(vh(&a, i) >> s)); } EMITV(r);
        // quadword shifts / rotates
        Q qa = toq(a);
        EMITV(fromq(qshl(qa, n & 7)));
        EMITV(fromq((n & 31) > 15 ? (Q){0, 0} : qshl(qa, 8 * (n & 31))));
        EMITV(fromq(((n >> 3) & 31) > 15 ? (Q){0, 0} : qshl(qa, 8 * ((n >> 3) & 31))));
        EMITV(fromq(qrotl(qa, n & 7)));
        EMITV(fromq(qrotl(qa, 8 * (n & 15))));
        EMITV(fromq(qrotl(qa, 8 * ((n >> 3) & 15))));
        EMITV(fromq(qshr(qa, (0u - n) & 7)));
        EMITV(fromq(((0u - n) & 31) > 15 ? (Q){0, 0} : qshr(qa, 8 * ((0u - n) & 31))));
        EMITV(fromq(((0u - (n >> 3)) & 31) > 15 ? (Q){0, 0} : qshr(qa, 8 * ((0u - (n >> 3)) & 31))));
        // counts, gathers, masks
        for (int k = 0; k < 16; k++) vsetb(&r, k, (u8)__builtin_popcount(vb(&a, k))); EMITV(r);
        for (int i = 0; i < 4; i++) r.w[i] = a.w[i] ? (u32)__builtin_clz(a.w[i]) : 32; EMITV(r);
        r.w[1] = r.w[2] = r.w[3] = 0; r.w[0] = 0; for (int i = 0; i < 4; i++) r.w[0] |= (a.w[i] & 1) << (3 - i); EMITV(r);
        r.w[0] = 0; for (int k = 0; k < 16; k++) r.w[0] |= (u32)(vb(&a, k) & 1) << (15 - k); EMITV(r);
        r.w[0] = 0; for (int k = 0; k < 8; k++) r.w[0] |= (u32)(vh(&a, k) & 1) << (7 - k); EMITV(r);
        for (int k = 0; k < 16; k++) vsetb(&r, k, (n >> (15 - k)) & 1 ? 0xFF : 0); EMITV(r);
        for (int k = 0; k < 8; k++) vseth(&r, k, (n >> (7 - k)) & 1 ? 0xFFFF : 0); EMITV(r);
        for (int k = 0; k < 4; k++) r.w[k] = (n >> (3 - k)) & 1 ? ~0u : 0; EMITV(r);
        // byte arithmetic
        for (int k = 0; k < 16; k++) vsetb(&r, k, (u8)((vb(&a, k) + vb(&b, k) + 1) >> 1)); EMITV(r);
        for (int k = 0; k < 16; k++) { int d = vb(&a, k) - vb(&b, k); vsetb(&r, k, (u8)(d < 0 ? -d : d)); } EMITV(r);
        // sumb: the bytes of the second operand (RB) sum into the even (upper) halfword
        for (int i = 0; i < 4; i++) {
            u32 sa = 0, sb = 0;
            for (int k = 0; k < 4; k++) { sa += vb(&a, 4 * i + k); sb += vb(&b, 4 * i + k); }
            r.w[i] = (sb << 16) | sa;
        }
        EMITV(r);
        // extends
        for (int i = 0; i < 8; i++) vseth(&r, i, (u16)(s16)(s8)vb(&a, 2 * i + 1)); EMITV(r);
        for (int i = 0; i < 4; i++) r.w[i] = (u32)(s32)(s16)vh(&a, 2 * i + 1); EMITV(r);
        for (int i = 0; i < 2; i++) { s64 x = (s32)a.w[2 * i + 1]; r.w[2 * i] = (u32)((u64)x >> 32); r.w[2 * i + 1] = (u32)x; } EMITV(r);
        r.w[0] = a.w[0] | a.w[1] | a.w[2] | a.w[3]; r.w[1] = r.w[2] = r.w[3] = 0; EMITV(r);
        // float <-> fixed conversions (scaled by 2^n, saturating, truncating)
        for (int i = 0; i < 4; i++) {
            float f = (float)((double)(s32)a.w[i] / 1024.0);
            double v = (double)f * 8.0;
            r.w[i] = v >= 2147483647.0 ? 0x7FFFFFFFu : v <= -2147483648.0 ? 0x80000000u : (u32)(s32)v;
        }
        EMITV(r);
        for (int i = 0; i < 4; i++) {
            float f = (float)((double)a.w[i] / 256.0);
            double v = (double)f * 32.0;
            r.w[i] = v >= 4294967295.0 ? 0xFFFFFFFFu : v <= 0 ? 0 : (u32)v;
        }
        EMITV(r);
        for (int i = 0; i < 4; i++) r.w[i] = fbits((float)((double)(s32)a.w[i] / 128.0)); EMITV(r);
        for (int i = 0; i < 4; i++) r.w[i] = fbits((float)((double)a.w[i] / 4.0)); EMITV(r);
#endif
    }
    return count;
}
