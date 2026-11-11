// Does a preserve_all call keep the upper halves of ymm registers the caller holds live? clang 22.1.3, Win64: no.
// clang-cl /O2 /arch:AVX2 preserve_all_ymm_hot.cpp preserve_all_ymm_cold.cpp /Fe:t.exe && t.exe  ->  "64 64 0 0" (expected 64 64 64 64;
// preserve_most and plain calls give that). Not part of the build: the reason RFOM_XF_COLD (spu_recomp.hpp) is preserve_most.
#include <immintrin.h>
#include <cstdio>
extern "C" __attribute__((noinline, preserve_all)) __m128 cold(__m128 r, const float& x);
__attribute__((noinline)) __m256d hot(const int* p, int n, const float* special) {
    const __m256d scale = _mm256_set1_pd(0.00390625);
    __m256d acc = _mm256_setzero_pd();
    for (int i = 0; i < n; i++) {
        __m128 h = _mm_set1_ps(float(p[i]));
        if (__builtin_expect(p[i] == 7, 0)) h = cold(h, *special);
        acc = _mm256_add_pd(acc, _mm256_mul_pd(_mm256_cvtps_pd(h), scale));
    }
    return acc;
}
int main(int argc, char**) {
    int v[64];
    for (int i = 0; i < 64; i++) v[i] = 256;
    v[5] = argc == 1 ? 7 : 256;  // one cold call
    float s = 256.0f;
    double out[4];
    _mm256_storeu_pd(out, hot(v, 64, &s));
    std::printf("%g %g %g %g (expect 64 in every lane)\n", out[0], out[1], out[2], out[3]);
    return out[3] == 64.0 ? 0 : 1;
}
