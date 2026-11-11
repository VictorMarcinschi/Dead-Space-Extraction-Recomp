// MFC: DMA get/put (incl. small transfers), list DMA, atomic lock-line
// increments, tag status, decrementer. Main memory at 0x10000000 is filled by
// the runner with pattern(ea) = (ea * 7 + 3) & 0xFF; natively the same values
// are computed from the pattern directly.
#include "test.h"
#if defined(__SPU__)
#include <spu_mfcio.h>
#endif

#define EA_BASE 0x10000000u
static u8 pattern(u32 ea) { return (u8)(ea * 7 + 3); }

static u32 hash(const u8* p, u32 n) { u32 h = 2166136261u; for (u32 i = 0; i < n; i++) h = (h ^ p[i]) * 16777619u; return h; }

static u8 g_buf[4096] __attribute__((aligned(128)));
static u8 g_line[128] __attribute__((aligned(128)));
#if defined(__SPU__)
static mfc_list_element_t g_list[4] __attribute__((aligned(8)));
static void wait_tag(u32 tag) { mfc_write_tag_mask(1u << tag); mfc_read_tag_status_all(); }
#endif

unsigned test_main(unsigned* out) {
    unsigned count = 0;
    // 1. plain get
#if defined(__SPU__)
    mfc_get(g_buf, EA_BASE + 0x100, 1024, 3, 0, 0);
    wait_tag(3);
#else
    for (u32 i = 0; i < 1024; i++) g_buf[i] = pattern(EA_BASE + 0x100 + i);
#endif
    EMIT(hash(g_buf, 1024));
    // 2. put modified data, get it back elsewhere
    for (u32 i = 0; i < 1024; i++) g_buf[i] ^= (u8)(i * 13);
    u32 h_put = hash(g_buf, 1024);
#if defined(__SPU__)
    mfc_put(g_buf, EA_BASE + 0x1000, 1024, 4, 0, 0);
    wait_tag(4);
    for (u32 i = 0; i < 1024; i++) g_buf[i] = 0;
    mfc_get(g_buf + 1024, EA_BASE + 0x1000, 1024, 5, 0, 0);
    wait_tag(5);
    EMIT(hash(g_buf + 1024, 1024) == h_put);
#else
    EMIT(1);
#endif
    EMIT(h_put);
    // 3. small transfers at natural alignment
    for (u32 sz = 1; sz <= 8; sz <<= 1) {
        u32 off = 0x200 + sz * 16 + (sz < 16 ? sz : 0);
#if defined(__SPU__)
        mfc_get(g_buf + 2048 + (off & 15), EA_BASE + off, sz, 6, 0, 0);
        wait_tag(6);
        u32 v = 0;
        for (u32 k = 0; k < sz; k++) v = (v << 8) | g_buf[2048 + (off & 15) + k];
#else
        u32 v = 0;
        for (u32 k = 0; k < sz && k < 4; k++) v = (v << 8) | pattern(EA_BASE + off + k);
        if (sz == 8) { v = 0; for (u32 k = 0; k < 8; k++) v = (v << 8) | pattern(EA_BASE + off + k); }
#endif
        EMIT(v);
    }
    // 4. list get: four pieces gathered contiguously
    static const u32 eas[4] = {0x3000, 0x3480, 0x3123 & ~15u, 0x3900};
    static const u32 sizes[4] = {64, 128, 32, 256};
#if defined(__SPU__)
    for (int k = 0; k < 4; k++) { g_list[k].notify = 0; g_list[k].reserved = 0; g_list[k].size = sizes[k]; g_list[k].eal = EA_BASE + eas[k]; }
    mfc_getl(g_buf, EA_BASE, g_list, sizeof(g_list), 7, 0, 0);
    wait_tag(7);
#else
    {
        u32 o = 0;
        for (int k = 0; k < 4; k++) { for (u32 i = 0; i < sizes[k]; i++) g_buf[o + i] = pattern(EA_BASE + eas[k] + i); o += sizes[k]; }
    }
#endif
    EMIT(hash(g_buf, 64 + 128 + 32 + 256));
    // 5. atomic increments of a word with getllar/putllc
    u32 base_word = (u32)pattern(EA_BASE + 0x2000) << 24 | (u32)pattern(EA_BASE + 0x2001) << 16 |
                    (u32)pattern(EA_BASE + 0x2002) << 8 | pattern(EA_BASE + 0x2003);
#if defined(__SPU__)
    u32 fails = 0;
    for (int k = 0; k < 100; k++) {
        for (;;) {
            mfc_getllar(g_line, EA_BASE + 0x2000, 0, 0);
            (void)mfc_read_atomic_status();
            *(u32*)g_line += 1;
            mfc_putllc(g_line, EA_BASE + 0x2000, 0, 0);
            if (mfc_read_atomic_status() == 0) break;
            fails++;
        }
    }
    mfc_get(g_buf, EA_BASE + 0x2000, 16, 8, 0, 0);
    wait_tag(8);
    EMIT(*(u32*)g_buf);
    EMIT(fails);
#else
    EMIT(base_word + 100);
    EMIT(0);
#endif
    // 6. decrementer counts down, channel counts
#if defined(__SPU__)
    spu_writech(SPU_WrDec, 0x7FFFFFFF);
    u32 d0 = spu_readch(SPU_RdDec);
    for (volatile int k = 0; k < 2000; k++) {}
    u32 d1 = spu_readch(SPU_RdDec);
    EMIT(d1 < d0);
    EMIT(spu_readchcnt(MFC_WrTagUpdate));
    EMIT(spu_readchcnt(SPU_WrOutMbox));
    EMIT(spu_readchcnt(SPU_RdInMbox));
#else
    EMIT(1); EMIT(1); EMIT(1); EMIT(0);
#endif
    return count;
}
