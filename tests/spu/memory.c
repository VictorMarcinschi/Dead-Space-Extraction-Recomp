// Memory access patterns: byte/halfword/word stores and loads at every
// alignment (shufb/cbd/chd/cwd sequences on the SPU), structs, copies.
#include "test.h"

struct S { u8 a; u16 b; u32 c; u8 d[5]; s16 e; u64 f; };

static u8 g_bytes[256];
static struct S g_s[8];

static NOINLINE void copy(u8* d, const u8* s, u32 n) { while (n--) *d++ = *s++; }
static NOINLINE u32 sum_bytes(const u8* p, u32 n) { u32 s = 0; while (n--) s = s * 31 + *p++; return s; }

unsigned test_main(unsigned* out) {
    unsigned count = 0;
    for (u32 i = 0; i < 256; i++) g_bytes[i] = (u8)(rnd() >> 13);
    for (u32 i = 0; i < 64; i++) {
        u32 o = rnd() & 0x7F;
        g_bytes[o] = (u8)i;
        st16(&g_bytes[(o & ~1u) + 2], (u16)(i * 0x1234));
        st32(&g_bytes[(o & ~3u) + 64], i * 0x9E3779B9u);
        EMIT(g_bytes[(o * 7) & 0xFF]);
        EMIT(ld16(&g_bytes[((o * 5) & 0xFE)]));
        EMIT(ld32(&g_bytes[((o * 3) & 0xFC)]));
        EMIT((s32)(s16)ld16(&g_bytes[((o * 11) & 0xFE)]));
        EMIT((s32)(s8)g_bytes[(o * 13) & 0xFF]);
    }
    for (u32 i = 0; i < 8; i++) {
        g_s[i].a = (u8)rnd(); g_s[i].b = (u16)rnd(); g_s[i].c = rnd();
        for (u32 k = 0; k < 5; k++) g_s[i].d[k] = (u8)(rnd() >> 7);
        g_s[i].e = (s16)rnd(); g_s[i].f = ((u64)rnd() << 32) | rnd();
    }
    struct S t = g_s[3];
    g_s[5] = t;
    for (u32 i = 0; i < 8; i++) {
        EMIT(g_s[i].a); EMIT(g_s[i].b); EMIT(g_s[i].c); EMIT(g_s[i].d[i % 5]); EMIT((s32)g_s[i].e); EMIT64(g_s[i].f);
    }
    for (u32 n = 1; n < 40; n += 3) {
        copy(&g_bytes[n + 100], &g_bytes[n], n + 7);
        EMIT(sum_bytes(&g_bytes[n % 9], 200));
    }
    return count;
}
