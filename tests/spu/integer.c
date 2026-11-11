// Integer semantics: 8/16/32/64-bit arithmetic, division (libgcc on the SPU),
// shifts, rotates, compares, bit counting, switch jump tables, indirect calls.
#include "test.h"

static NOINLINE u32 rotl32(u32 x, u32 s) { s &= 31; return s ? (x << s) | (x >> (32 - s)) : x; }
static NOINLINE u32 fib(u32 n) { return n < 2 ? n : fib(n - 1) + fib(n - 2); }

static NOINLINE u32 sw(u32 k, u32 x) {
    switch (k) {
    case 0: return x + 1;
    case 1: return x * 3;
    case 2: return x ^ 0x5A5A5A5Au;
    case 3: return x >> 3;
    case 4: return ~x;
    case 5: return x - 7;
    case 6: return x << 2;
    case 7: return x | 0x80000001u;
    case 8: return x & 0x0F0F0F0Fu;
    case 9: return x / 7u;
    default: return 0xDEADu;
    }
}

typedef u32 (*binop)(u32, u32);
static NOINLINE u32 op_add(u32 a, u32 b) { return a + b; }
static NOINLINE u32 op_sub(u32 a, u32 b) { return a - b; }
static NOINLINE u32 op_mul(u32 a, u32 b) { return a * b; }
static NOINLINE u32 op_min(u32 a, u32 b) { return a < b ? a : b; }
static binop const g_ops[4] = {op_add, op_sub, op_mul, op_min};

static NOINLINE u32 clz32(u32 x) { u32 n = 0; if (!x) return 32; while (!(x & 0x80000000u)) { x <<= 1; n++; } return n; }
static NOINLINE u32 popcnt32(u32 x) { u32 n = 0; while (x) { n += x & 1; x >>= 1; } return n; }

unsigned test_main(unsigned* out) {
    unsigned count = 0;
    for (int it = 0; it < 64; it++) {
        u32 a = rnd(), b = rnd(), c = rnd() | 1;
        s32 sa = (s32)a, sb = (s32)b;
        EMIT(a + b); EMIT(a - b); EMIT(a * b); EMIT(a & b); EMIT(a | b); EMIT(a ^ b); EMIT(~a);
        EMIT(a / c); EMIT(a % c);
        s32 sc = (s32)(c >> 1) | 1;
        EMIT((u32)(sa / sc)); EMIT((u32)(sa % sc));
        EMIT(a << (b & 31)); EMIT(a >> (b & 31)); EMIT((u32)(sa >> (b & 31)));
        EMIT(rotl32(a, b));
        EMIT(a < b); EMIT(sa < sb); EMIT(a == b); EMIT(sa >= sb);
        EMIT(clz32(a >> (b & 15))); EMIT(popcnt32(a));
        EMIT(__builtin_clz(a | 1)); EMIT(__builtin_popcount(b));
        // 16 / 8 bit
        u16 ha = (u16)a, hb = (u16)b;
        s16 sha = (s16)a, shb = (s16)b;
        EMIT((u16)(ha + hb)); EMIT((u16)(ha * hb)); EMIT((s32)(s16)(sha - shb)); EMIT((u32)(s32)sha);
        u8 ba = (u8)a, bb = (u8)b;
        s8 sba = (s8)a;
        EMIT((u8)(ba + bb)); EMIT((u8)(ba * bb)); EMIT((u32)(s32)sba); EMIT(ba > bb);
        // 64 bit
        u64 la = ((u64)a << 32) | b, lb = ((u64)c << 32) | rnd();
        s64 sla = (s64)la;
        EMIT64(la + lb); EMIT64(la - lb); EMIT64(la * lb); EMIT64(la / (lb | 1)); EMIT64(la % (lb | 1));
        EMIT64(la << (a & 63)); EMIT64(la >> (b & 63)); EMIT64((u64)(sla >> (c & 63)));
        EMIT(la < lb); EMIT(sla < (s64)lb);
        EMIT64((u64)(s64)sa * (u64)(s64)sb);
        EMIT64((u64)a * b);
        // control flow
        EMIT(sw(a % 12, b));
        EMIT(g_ops[a & 3](b, c));
    }
    EMIT(fib(20));
    return count;
}
