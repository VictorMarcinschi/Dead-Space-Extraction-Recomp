#include <immintrin.h>
#include <cmath>
extern "C" __attribute__((noinline, preserve_all)) __m128 cold(__m128 r, const float& x);
__attribute__((noinline)) double helper(double a) { return std::exp(a) * 0.0; }  // a CRT call
extern "C" __m128 cold(__m128 r, const float& x) {
    volatile double t = helper(double(x));
    return _mm_set1_ps(x + float(t));
}
