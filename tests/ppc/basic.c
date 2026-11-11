// Differential test program: built natively (reference) and for PPC64 (then
// statically recompiled). Both builds must print identical output.
#include <stdint.h>
#include <stddef.h>

typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef uint64_t u64;
typedef int8_t s8; typedef int16_t s16; typedef int32_t s32; typedef int64_t s64;

#ifdef __powerpc64__
static void out_write(const char* s, unsigned long n) {
    register unsigned long r3 __asm__("r3") = 0;
    register unsigned long r4 __asm__("r4") = (unsigned long)s;
    register unsigned long r5 __asm__("r5") = n;
    register unsigned long r6 __asm__("r6") = 0;
    register unsigned long r11 __asm__("r11") = 403;
    __asm__ volatile("sc" : "+r"(r3), "+r"(r4), "+r"(r5), "+r"(r6), "+r"(r11)
                     : : "memory", "r0", "r7", "r8", "r9", "r10", "r12", "cr0", "ctr", "xer");
}
static void do_exit(long c) {
    register long r3 __asm__("r3") = c;
    register long r11 __asm__("r11") = 22;
    __asm__ volatile("sc" : "+r"(r3), "+r"(r11) : : "memory");
    for (;;) {}
}
void* memcpy(void* d, const void* s, size_t n) { volatile u8* dd = d; const u8* ss = s; while (n--) *dd++ = *ss++; return d; }
void* memset(void* d, int c, size_t n) { volatile u8* dd = d; while (n--) *dd++ = (u8)c; return d; }
#define NOINLINE __attribute__((noinline))
#else
#include <stdio.h>
#include <string.h>
static void out_write(const char* s, unsigned long n) { fwrite(s, 1, n, stdout); }
#define NOINLINE __attribute__((noinline))
#endif

#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
#define BE16(x) __builtin_bswap16(x)
#define BE32(x) __builtin_bswap32(x)
#define BE64(x) __builtin_bswap64(x)
#else
#define BE16(x) (x)
#define BE32(x) (x)
#define BE64(x) (x)
#endif

// ---------------------------------------------------------------------------
static char obuf[256];
static int opos;
static void flush(void) { out_write(obuf, opos); opos = 0; }
static void putc_(char c) { obuf[opos++] = c; if (opos == sizeof(obuf)) flush(); }
static void puts_(const char* s) { while (*s) putc_(*s++); }
static void puthex(u64 v) { for (int i = 60; i >= 0; i -= 4) putc_("0123456789abcdef"[(v >> i) & 15]); }
static u64 g_hash;
static void puthex(u64 v);
static void putc_(char c);
static void mix(u64 v) {
#ifdef VERBOSE
    puthex(v); putc_('\n');
#endif
    g_hash ^= v; g_hash *= 0x100000001b3ull; g_hash ^= g_hash >> 29; }
static void report(const char* name) { puts_(name); putc_(' '); puthex(g_hash); putc_('\n'); g_hash = 0xcbf29ce484222325ull; }

// Opaque values (prevent constant folding)
static volatile u64 vals_v[] = {
    0, 1, 2, 3, 7, 31, 32, 33, 63, 64, 100, 255, 256, 0x7fff, 0x8000, 0xffff, 0x10000,
    0x7fffffff, 0x80000000, 0xffffffff, 0x100000000ull, 0x123456789abcdef0ull,
    0x7fffffffffffffffull, 0x8000000000000000ull, 0xffffffffffffffffull, 0xfffffffffffffffeull,
    0xdeadbeefcafebabeull, 0x0000000080000001ull, 0xffffffff80000000ull, 12345, (u64)-12345, 1000000007,
};
#define NV (sizeof(vals_v) / sizeof(vals_v[0]))
static u64 vals[NV];

// ---------------------------------------------------------------------------
NOINLINE static void test_int32(void) {
    for (unsigned i = 0; i < NV; i++)
        for (unsigned j = 0; j < NV; j++) {
            u32 a = (u32)vals[i], b = (u32)vals[j];
            s32 sa = (s32)a, sb = (s32)b;
            mix(a + b); mix(a - b); mix(a * b); mix((u32)(sa * sb));
            mix(a & b); mix(a | b); mix(a ^ b); mix(a & ~b); mix(~(a | b));
            mix(a << (b & 31)); mix(a >> (b & 31)); mix((u32)(sa >> (b & 31)));
            mix((a << (b & 31)) | (a >> ((32 - (b & 31)) & 31)));
            if (b) { mix(a / b); mix(a % b); }
            if (sb && !(sa == (s32)0x80000000 && sb == -1)) { mix((u32)(sa / sb)); mix((u32)(sa % sb)); }
            mix(a < b); mix(sa < sb); mix(a == b); mix(sa >= sb);
            mix(sa < sb ? sa : sb); mix(a > b ? a : b);
            mix((u64)a * b); mix((u64)((s64)sa * sb));
            mix((u32)(((u64)a * b) >> 32)); mix((u32)(((s64)sa * sb) >> 32));
            mix((s64)(s16)a); mix((s64)(s8)b); mix((u16)a); mix((u8)b);
            mix((a >> 5) & 0x3ff); mix((a & 0xfff00fff) | ((b & 0xff) << 12));
        }
    report("int32");
}

NOINLINE static void test_int64(void) {
    for (unsigned i = 0; i < NV; i++)
        for (unsigned j = 0; j < NV; j++) {
            u64 a = vals[i], b = vals[j];
            s64 sa = (s64)a, sb = (s64)b;
            mix(a + b); mix(a - b); mix(a * b);
            mix(a & b); mix(a | b); mix(a ^ b); mix(a & ~b); mix(a | ~b); mix(~(a & b));
            mix(a << (b & 63)); mix(a >> (b & 63)); mix((u64)(sa >> (b & 63)));
            mix((a << (b & 63)) | (a >> ((64 - (b & 63)) & 63)));
            if (b) { mix(a / b); mix(a % b); }
            if (sb && !(sa == (s64)0x8000000000000000ull && sb == -1)) { mix((u64)(sa / sb)); mix((u64)(sa % sb)); }
            mix(a < b); mix(sa < sb); mix(a != b);
            unsigned __int128 p = (unsigned __int128)a * b;
            mix((u64)(p >> 64)); mix((u64)p);
            __int128 q = (__int128)sa * sb;
            mix((u64)(q >> 64));
            unsigned __int128 s = ((unsigned __int128)a << 64 | b) + ((unsigned __int128)b << 64 | a);
            mix((u64)(s >> 64)); mix((u64)s);
            unsigned __int128 d = ((unsigned __int128)a << 64 | b) - ((unsigned __int128)b << 64 | a);
            mix((u64)(d >> 64)); mix((u64)d);
            mix((a >> 13) & 0x1ffffff); mix((a & 0xffff0000ffff0000ull) | (b >> 48));
            mix((u64)(s64)(s32)a);
        }
    for (unsigned i = 0; i < NV; i++) {
        u64 a = vals[i];
        mix(a ? (u64)__builtin_clzll(a) : 64); mix((u32)a ? (u64)__builtin_clz((u32)a) : 32);
    }
    report("int64");
}

// Switch: compiled to a jump table.
NOINLINE static u32 sw(u32 x) {
    switch (x) {
    case 0: return 11; case 1: return 23; case 2: return 37; case 3: return 41;
    case 4: return 53; case 5: return 67; case 6: return 71; case 7: return 89;
    case 8: return 97; case 9: return 101; case 10: return 113; case 11: return 127;
    case 13: return 139; case 15: return 151;
    default: return x * 3;
    }
}
static NOINLINE u64 f_add(u64 a, u64 b) { return a + b; }
static NOINLINE u64 f_mul(u64 a, u64 b) { return a * b; }
static NOINLINE u64 f_xor(u64 a, u64 b) { return a ^ b; }
static u64 (*const ftab[])(u64, u64) = {f_add, f_mul, f_xor};
static NOINLINE u64 fib(u64 n) { return n < 2 ? n : fib(n - 1) + fib(n - 2); }

NOINLINE static void test_control(void) {
    for (u32 i = 0; i < 20; i++) mix(sw(i));
    for (unsigned i = 0; i < NV; i++) mix(ftab[i % 3](vals[i], vals[(i + 1) % NV]));
    mix(fib(20));
    u64 acc = 0;
    for (u64 i = 0; i < 1000; i++) { if (i % 3 == 0) continue; acc += i * i; if (acc > 100000000) break; }
    mix(acc);
    report("control");
}

// ---------------------------------------------------------------------------
static volatile double dv[] = {0.0, -0.0, 1.0, -1.0, 0.5, 3.14159265358979, -2.718281828, 1e10, -1e-10,
                               123456.789, 2147483647.0, -2147483648.0, 4294967296.5, 1e300, 65504.0, 0.1};
#define ND (sizeof(dv) / sizeof(dv[0]))

static u64 dbits(double d) { u64 u; memcpy(&u, &d, 8); return u; }
static u32 fbits(float f) { u32 u; memcpy(&u, &f, 4); return u; }

NOINLINE static void test_fp(void) {
    for (unsigned i = 0; i < ND; i++)
        for (unsigned j = 0; j < ND; j++) {
            double a = dv[i], b = dv[j];
            mix(dbits(a + b)); mix(dbits(a - b)); mix(dbits(a * b));
            if (b != 0.0) mix(dbits(a / b));
            mix(a < b); mix(a == b); mix(a >= b);
            mix(dbits(__builtin_fma(a, b, 1.5)));
            float fa = (float)a, fb = (float)b;
            mix(fbits(fa + fb)); mix(fbits(fa * fb)); mix(fbits(fa - fb));
            if (fb != 0.0f) mix(fbits(fa / fb));
            mix(dbits(a < b ? a : b));
        }
    for (unsigned i = 0; i < ND; i++) {
        double a = dv[i];
        if (a >= 0) mix(dbits(__builtin_sqrt(a)));
        if (a > -2147483648.0 && a < 2147483647.0) mix((u32)(s32)a);
        if (a > -9.2e18 && a < 9.2e18) mix((u64)(s64)a);
        mix(dbits((double)(s64)vals[i])); mix(dbits((double)(s32)vals[i]));
        mix(fbits((float)a)); mix(dbits(-a)); mix(dbits(__builtin_fabs(a)));
        mix(fbits((float)(s32)vals[i]));
    }
    report("fp");
}

// ---------------------------------------------------------------------------
struct S { u8 a; u16 b; u32 c; u64 d; s8 e; s16 f; s32 g; };
static struct S sarr[8];
static u8 bytes[64] __attribute__((aligned(16)));

NOINLINE static void test_mem(void) {
    for (int i = 0; i < 8; i++) {
        sarr[i].a = (u8)vals[i + 3]; sarr[i].b = (u16)vals[i + 5]; sarr[i].c = (u32)vals[i + 7];
        sarr[i].d = vals[i + 9]; sarr[i].e = (s8)vals[i + 11]; sarr[i].f = (s16)vals[i + 13]; sarr[i].g = (s32)vals[i + 15];
    }
    struct S t = sarr[3]; sarr[0] = t;
    for (int i = 0; i < 8; i++) {
        mix(sarr[i].a); mix(sarr[i].b); mix(sarr[i].c); mix(sarr[i].d);
        mix((u64)(s64)sarr[i].e); mix((u64)(s64)sarr[i].f); mix((u64)(s64)sarr[i].g);
    }
    for (int i = 0; i < 64; i++) bytes[i] = (u8)(i * 37 + 11);
    for (int off = 0; off < 8; off++) {
        u32 w; memcpy(&w, bytes + off, 4); mix(BE32(w));
        u64 q; memcpy(&q, bytes + off + 3, 8); mix(BE64(q));
        u16 h; memcpy(&h, bytes + off + 1, 2); mix(BE16(h));
    }
    report("mem");
}

NOINLINE static void test_atomic(void) {
    static u32 a32; static u64 a64;
    for (int i = 0; i < 100; i++) {
        mix(__atomic_fetch_add(&a32, (u32)i * 7, __ATOMIC_SEQ_CST));
        mix(__atomic_fetch_xor(&a64, vals[i % NV], __ATOMIC_SEQ_CST));
        u32 exp = a32;
        mix(__atomic_compare_exchange_n(&a32, &exp, exp + 1, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST));
    }
    mix(a32); mix(a64);
    report("atomic");
}

// ---------------------------------------------------------------------------
typedef s32 v4si __attribute__((vector_size(16)));
typedef u32 v4ui __attribute__((vector_size(16)));
typedef s16 v8hi __attribute__((vector_size(16)));
typedef u8 v16qi __attribute__((vector_size(16)));
typedef float v4sf __attribute__((vector_size(16)));

static v4si vin[8] __attribute__((aligned(16)));
static v4sf fin[8] __attribute__((aligned(16)));
static void mixv(v4si v) { for (int i = 0; i < 4; i++) mix((u32)v[i]); }
static void mixh(v8hi v) { for (int i = 0; i < 8; i++) mix((u16)v[i]); }
static void mixq(v16qi v) { for (int i = 0; i < 16; i++) mix(v[i]); }
static void mixf(v4sf v) { for (int i = 0; i < 4; i++) mix(fbits(v[i])); }

NOINLINE static void test_vec(void) {
    for (int i = 0; i < 8; i++)
        for (int k = 0; k < 4; k++) {
            vin[i][k] = (s32)vals[(i * 4 + k) % NV];
            fin[i][k] = (float)dv[(i * 4 + k) % ND] * 0.25f;
        }
    for (int i = 0; i < 8; i++) {
        v4si a = vin[i], b = vin[(i + 3) & 7];
        mixv(a + b); mixv(a - b); mixv(a & b); mixv(a | b); mixv(a ^ b);
        mixv(a > b); mixv(a == b);
        mixv((v4si)((v4ui)a >> ((v4ui)b & 31))); mixv(a << (b & 31)); mixv(a >> (b & 31));
        mixv(__builtin_shufflevector(a, b, 0, 5, 2, 7));
        mixv(__builtin_shufflevector(a, b, 3, 2, 1, 0));
        mixv(a * b);
        v8hi h, hb; v16qi q, qb;
        for (int k = 0; k < 8; k++) { h[k] = (s16)vals[(i + k) % NV]; hb[k] = (s16)(vals[(i * 3 + k) % NV] >> 3); }
        for (int k = 0; k < 16; k++) { q[k] = (u8)vals[(i + k) % NV]; qb[k] = (u8)(vals[(i * 5 + k) % NV] >> 5); }
        mixh(h + hb); mixh(h * hb); mixh(h > hb); mixh(h >> (hb & 15));
        mixq(q + qb); mixq(q < qb); mixq(q - qb); mixq(q >> (qb & 7));
        mixq(__builtin_shufflevector(q, qb, 1, 17, 3, 19, 5, 21, 7, 23, 9, 25, 11, 27, 13, 29, 15, 31));
        mixq(__builtin_shufflevector(q, qb, 0, 16, 1, 17, 2, 18, 3, 19, 4, 20, 5, 21, 6, 22, 7, 23));
        mixh(__builtin_shufflevector(h, hb, 4, 12, 5, 13, 6, 14, 7, 15));
        v4sf fa = fin[i], fb = fin[(i + 5) & 7];
        mixf(fa + fb); mixf(fa - fb); mixf(fa * fb); mixv(fa > fb);
        mixf(fa * fb + fa);
        mixf(__builtin_shufflevector(fa, fb, 0, 4, 1, 5));
        v4si m = a; for (int k = 0; k < 4; k++) m[k] = a[k] < b[k] ? a[k] : b[k]; mixv(m);
    }
    report("vec");
}

// Auto-vectorizable loops over arrays.
static s32 arr_a[256] __attribute__((aligned(16))), arr_b[256] __attribute__((aligned(16)));
static float farr[256] __attribute__((aligned(16)));
NOINLINE static void test_loops(void) {
    for (int i = 0; i < 256; i++) { arr_a[i] = (s32)(vals[i % NV] ^ (u64)i * 2654435761u); arr_b[i] = i * 31 - 1000; farr[i] = (float)i * 0.75f - 50.0f; }
    s32 sum = 0; float fs = 0;
    for (int i = 0; i < 256; i++) { arr_a[i] = arr_a[i] + arr_b[i] * 3; sum += arr_a[i]; }
    for (int i = 0; i < 256; i++) fs += farr[i] * farr[i];
    for (int i = 0; i < 255; i++) arr_b[i] = arr_a[i + 1] - arr_a[i];
    for (int i = 0; i < 256; i++) mix((u32)arr_b[i]);
    mix((u32)sum); mix(fbits(fs));
    report("loops");
}

int test_main(void) {
    g_hash = 0xcbf29ce484222325ull;
    for (unsigned i = 0; i < NV; i++) vals[i] = vals_v[i];
    test_int32();
    test_int64();
    test_control();
    test_fp();
    test_mem();
    test_atomic();
    test_vec();
    test_loops();
    puts_("done\n");
    flush();
    return 0;
}

#ifdef __powerpc64__
void _start(void) { do_exit(test_main()); }
#else
int main(void) { return test_main(); }
#endif
