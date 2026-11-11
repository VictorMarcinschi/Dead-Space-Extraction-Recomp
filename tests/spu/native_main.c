// Native side of the SPU differential tests: runs test_main and prints the
// same format as rfom-spu-run --out. FP_MODE_RZ selects the SPU single
// precision mode (round toward zero, flush denormals) for float tests.
#include <stdio.h>
#if defined(FP_MODE_RZ)
#include <xmmintrin.h>
#endif

unsigned test_main(unsigned* out);
static unsigned g_buf[16384];

int main(void) {
#if defined(FP_MODE_RZ)
    _mm_setcsr(0x1F80 | 0x6000 | 0x8000 | 0x0040);
#endif
    unsigned n = test_main(g_buf);
    printf("result %08X\n", n);
    for (unsigned i = 0; i < n; i++) printf("%08X\n", g_buf[i]);
    return 0;
}
