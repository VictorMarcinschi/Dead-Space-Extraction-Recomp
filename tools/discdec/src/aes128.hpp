// Minimal, dependency-free AES-128 (FIPS-197) with CBC helpers.
// Contains no keys: the disc key is supplied by the user at install time.
#pragma once
#include <cstdint>
#include <cstring>
#include <cstddef>
#if defined(__x86_64__) || defined(_M_X64)
#define AES128_HAVE_NI 1
#include <immintrin.h>
#if defined(_MSC_VER)
#include <intrin.h>
#else
#include <cpuid.h>
#endif
// GCC/Clang (including clang-cl, which also defines _MSC_VER) need the target
// attribute to use AES-NI intrinsics; MSVC proper does not support it.
#if defined(__clang__) || defined(__GNUC__)
#define AES128_TARGET_NI __attribute__((target("aes,sse2")))
#else
#define AES128_TARGET_NI
#endif
#endif

namespace aes {

using u8 = std::uint8_t;

namespace detail {
inline const u8* sbox() {
    static const u8 s[256] = {
        0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
        0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
        0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
        0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
        0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
        0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
        0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
        0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
        0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
        0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
        0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
        0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
        0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
        0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
        0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
        0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16};
    return s;
}
inline const u8* inv_sbox() {
    static u8 inv[256];
    static bool init = false;
    if (!init) { for (int i = 0; i < 256; i++) inv[sbox()[i]] = u8(i); init = true; }
    return inv;
}
inline u8 xt(u8 x) { return u8((x << 1) ^ ((x & 0x80) ? 0x1b : 0)); }
inline u8 mul_slow(u8 a, u8 b) {
    u8 r = 0;
    while (b) { if (b & 1) r ^= a; a = xt(a); b >>= 1; }
    return r;
}
struct MulTables {
    u8 m9[256], m11[256], m13[256], m14[256];
    MulTables() {
        for (int i = 0; i < 256; i++) {
            m9[i] = mul_slow(u8(i), 9); m11[i] = mul_slow(u8(i), 11);
            m13[i] = mul_slow(u8(i), 13); m14[i] = mul_slow(u8(i), 14);
        }
    }
};
inline const MulTables& mt() { static const MulTables t; return t; }
} // namespace detail

class AES128 {
public:
    explicit AES128(const u8 key[16]) {
        using namespace detail;
        detail::inv_sbox();
        std::memcpy(rk_, key, 16);
        u8 rcon = 1;
        for (int i = 16; i < 176; i += 4) {
            u8 t[4] = {rk_[i - 4], rk_[i - 3], rk_[i - 2], rk_[i - 1]};
            if (i % 16 == 0) {
                u8 tmp = t[0];
                t[0] = u8(sbox()[t[1]] ^ rcon); t[1] = sbox()[t[2]]; t[2] = sbox()[t[3]]; t[3] = sbox()[tmp];
                rcon = xt(rcon);
            }
            for (int k = 0; k < 4; k++) rk_[i + k] = u8(rk_[i - 16 + k] ^ t[k]);
        }
#ifdef AES128_HAVE_NI
        ni_ = cpu_has_aesni();
        if (ni_) init_ni();
#endif
    }
    ~AES128() {
        volatile u8* p = rk_; for (int i = 0; i < 176; i++) p[i] = 0;
#ifdef AES128_HAVE_NI
        volatile u8* q = reinterpret_cast<volatile u8*>(dk_); for (size_t i = 0; i < sizeof(dk_); i++) q[i] = 0;
#endif
    }

    void encrypt_block(const u8 in[16], u8 out[16]) const {
        using namespace detail;
        u8 s[16];
        for (int i = 0; i < 16; i++) s[i] = u8(in[i] ^ rk_[i]);
        for (int r = 1; r <= 10; r++) {
            u8 t[16];
            for (int i = 0; i < 16; i++) t[i] = sbox()[s[(i + 4 * (i % 4)) % 16]];  // SubBytes + ShiftRows
            if (r != 10) {
                for (int c = 0; c < 4; c++) {
                    u8* col = t + 4 * c;
                    u8 a0 = col[0], a1 = col[1], a2 = col[2], a3 = col[3];
                    col[0] = u8(xt(a0) ^ (xt(a1) ^ a1) ^ a2 ^ a3);
                    col[1] = u8(a0 ^ xt(a1) ^ (xt(a2) ^ a2) ^ a3);
                    col[2] = u8(a0 ^ a1 ^ xt(a2) ^ (xt(a3) ^ a3));
                    col[3] = u8((xt(a0) ^ a0) ^ a1 ^ a2 ^ xt(a3));
                }
            }
            for (int i = 0; i < 16; i++) s[i] = u8(t[i] ^ rk_[16 * r + i]);
        }
        std::memcpy(out, s, 16);
    }

    void decrypt_block(const u8 in[16], u8 out[16]) const {
        using namespace detail;
        const u8* is = inv_sbox();
        u8 s[16];
        for (int i = 0; i < 16; i++) s[i] = u8(in[i] ^ rk_[160 + i]);
        for (int r = 9; r >= 0; r--) {
            u8 t[16];
            // InvShiftRows + InvSubBytes
            for (int i = 0; i < 16; i++) t[(i + 4 * (i % 4)) % 16] = is[s[i]];
            for (int i = 0; i < 16; i++) t[i] ^= rk_[16 * r + i];
            if (r != 0) {
                for (int c = 0; c < 4; c++) {
                    u8* col = t + 4 * c;
                    u8 a0 = col[0], a1 = col[1], a2 = col[2], a3 = col[3];
                    const MulTables& m = mt();
                    col[0] = u8(m.m14[a0] ^ m.m11[a1] ^ m.m13[a2] ^ m.m9[a3]);
                    col[1] = u8(m.m9[a0] ^ m.m14[a1] ^ m.m11[a2] ^ m.m13[a3]);
                    col[2] = u8(m.m13[a0] ^ m.m9[a1] ^ m.m14[a2] ^ m.m11[a3]);
                    col[3] = u8(m.m11[a0] ^ m.m13[a1] ^ m.m9[a2] ^ m.m14[a3]);
                }
            }
            std::memcpy(s, t, 16);
        }
        std::memcpy(out, s, 16);
    }

    // CBC decrypt in place; len must be a multiple of 16.
    void cbc_decrypt(u8* data, size_t len, const u8 iv_in[16]) const {
#ifdef AES128_HAVE_NI
        if (ni_) { cbc_decrypt_ni(data, len, iv_in); return; }
#endif
        u8 iv[16], next[16];
        std::memcpy(iv, iv_in, 16);
        for (size_t o = 0; o < len; o += 16) {
            std::memcpy(next, data + o, 16);
            decrypt_block(data + o, data + o);
            for (int k = 0; k < 16; k++) data[o + k] ^= iv[k];
            std::memcpy(iv, next, 16);
        }
    }
    void cbc_encrypt(u8* data, size_t len, const u8 iv_in[16]) const {
        u8 iv[16];
        std::memcpy(iv, iv_in, 16);
        for (size_t o = 0; o < len; o += 16) {
            for (int k = 0; k < 16; k++) data[o + k] ^= iv[k];
            encrypt_block(data + o, data + o);
            std::memcpy(iv, data + o, 16);
        }
    }

private:
#ifdef AES128_HAVE_NI
    static bool cpu_has_aesni() {
#if defined(_MSC_VER)
        int r[4]; __cpuid(r, 1); return (r[2] >> 25) & 1;
#else
        unsigned a, b, c, d; if (!__get_cpuid(1, &a, &b, &c, &d)) return false; return (c >> 25) & 1;
#endif
    }
    AES128_TARGET_NI
    void init_ni() {
        for (int r = 0; r <= 10; r++) {
            __m128i k = _mm_loadu_si128(reinterpret_cast<const __m128i*>(rk_ + 16 * (10 - r)));
            dk_[r] = (r == 0 || r == 10) ? k : _mm_aesimc_si128(k);
        }
    }
    AES128_TARGET_NI
    void cbc_decrypt_ni(u8* data, size_t len, const u8 iv_in[16]) const {
        __m128i iv = _mm_loadu_si128(reinterpret_cast<const __m128i*>(iv_in));
        size_t o = 0;
        for (; o + 64 <= len; o += 64) {   // 4 blocks in parallel
            __m128i* p = reinterpret_cast<__m128i*>(data + o);
            __m128i c0 = _mm_loadu_si128(p), c1 = _mm_loadu_si128(p + 1), c2 = _mm_loadu_si128(p + 2), c3 = _mm_loadu_si128(p + 3);
            __m128i b0 = _mm_xor_si128(c0, dk_[0]), b1 = _mm_xor_si128(c1, dk_[0]), b2 = _mm_xor_si128(c2, dk_[0]), b3 = _mm_xor_si128(c3, dk_[0]);
            for (int r = 1; r < 10; r++) {
                b0 = _mm_aesdec_si128(b0, dk_[r]); b1 = _mm_aesdec_si128(b1, dk_[r]);
                b2 = _mm_aesdec_si128(b2, dk_[r]); b3 = _mm_aesdec_si128(b3, dk_[r]);
            }
            b0 = _mm_aesdeclast_si128(b0, dk_[10]); b1 = _mm_aesdeclast_si128(b1, dk_[10]);
            b2 = _mm_aesdeclast_si128(b2, dk_[10]); b3 = _mm_aesdeclast_si128(b3, dk_[10]);
            _mm_storeu_si128(p, _mm_xor_si128(b0, iv)); _mm_storeu_si128(p + 1, _mm_xor_si128(b1, c0));
            _mm_storeu_si128(p + 2, _mm_xor_si128(b2, c1)); _mm_storeu_si128(p + 3, _mm_xor_si128(b3, c2));
            iv = c3;
        }
        for (; o < len; o += 16) {
            __m128i* p = reinterpret_cast<__m128i*>(data + o);
            __m128i c = _mm_loadu_si128(p);
            __m128i b = _mm_xor_si128(c, dk_[0]);
            for (int r = 1; r < 10; r++) b = _mm_aesdec_si128(b, dk_[r]);
            b = _mm_aesdeclast_si128(b, dk_[10]);
            _mm_storeu_si128(p, _mm_xor_si128(b, iv));
            iv = c;
        }
    }
    __m128i dk_[11];
    bool ni_ = false;
#endif
    u8 rk_[176];
};

} // namespace aes
