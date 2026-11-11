// Single precision (run natively with round-toward-zero + flush-to-zero, the
// SPU's single-precision mode). Division and square root are produced by
// reciprocal-estimate sequences on the SPU (a few ulps off the correctly rounded
// quotient), so quotients are checked by a tolerance (masking low bits would
// still differ when the two results straddle a mask boundary).
#include "test.h"

static NOINLINE float madd(float a, float b, float c) { return a * b + c; }
// 1 when q is n / d to within 2^-19 relative error
static inline u32 quotient_ok(float q, float n, float d) {
    return __builtin_fabsf(q * d - n) <= __builtin_fabsf(n) * 0x1p-19f;
}

unsigned test_main(unsigned* out) {
    unsigned count = 0;
    for (int it = 0; it < 64; it++) {
        float a = (float)(s32)rnd() / 65536.0f, b = (float)(s32)(rnd() | 1) / 4096.0f;
        float c = (float)(rnd() & 0xFFFF) * 0.125f + 1.0f;
        EMIT(fbits(a + b)); EMIT(fbits(a - b)); EMIT(fbits(a * b)); EMIT(fbits(madd(a, b, c)));
        EMIT(a < b); EMIT(a == b); EMIT(a >= c);
        EMIT((u32)(s32)a); EMIT((u32)(s32)(b * 7.0f)); EMIT((u32)c);
        EMIT(fbits((float)(s32)rnd())); EMIT(fbits((float)(rnd() >> 3)));
        EMIT(fbits(a > b ? a : b));
        EMIT(fbits(-a)); EMIT(fbits(a < 0 ? -a : a));
        EMIT(quotient_ok(a / b, a, b)); EMIT(quotient_ok(c / 3.0f, c, 3.0f));
        EMIT((u32)(s32)(a / b * 0.001f));  // coarse value check
    }
    return count;
}
