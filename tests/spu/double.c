// Double precision (IEEE, round to nearest) and conversions to/from float and
// integers (libgcc helpers on the SPU).
#include "test.h"

unsigned test_main(unsigned* out) {
    unsigned count = 0;
    for (int it = 0; it < 64; it++) {
        // Multiplications by exact constants instead of divisions: SPU double division is a
        // software sequence whose last bit may differ from IEEE; it is checked approximately.
        double a = (double)(s32)rnd() * (1.0 / 3.0), b = (double)(s32)(rnd() | 1) * 1.5, c = (double)rnd();
        EMIT64(dbits(a + b)); EMIT64(dbits(a - b)); EMIT64(dbits(a * b)); EMIT64(dbits(a * b + c));
        EMIT(a < b); EMIT(a == c);
        EMIT((u32)(s32)a); EMIT((u32)(s32)(b * (1.0 / 1024.0)));
        EMIT64((u64)(s64)(c * 1000.0));
        EMIT(fbits((float)a)); EMIT64(dbits((double)(float)b));
        EMIT64(dbits(a / b) & ~0xFFFull);
        EMIT64(dbits((double)(s64)(((u64)rnd() << 32) | rnd())));
    }
    return count;
}
