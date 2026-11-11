// Shared helpers for SPU differential tests. Each test defines
//   unsigned test_main(unsigned* out)
// which writes 32-bit results and returns how many it wrote. The same source is
// built for the SPU (spu-elf-gcc, run on the interpreter) and natively; the
// outputs must be identical. Avoid undefined behaviour and endian-dependent
// type punning: results are always emitted as explicit 32-bit words.
#pragma once

typedef unsigned int u32;
typedef int s32;
typedef unsigned long long u64;
typedef long long s64;
typedef unsigned short u16;
typedef short s16;
typedef unsigned char u8;
typedef signed char s8;

#define NOINLINE __attribute__((noinline))

static u32 g_rng = 0x12345678u;
static inline u32 rnd(void) { g_rng = g_rng * 1664525u + 1013904223u; return g_rng; }

#define EMIT(x) (*out++ = (u32)(x), count++)
#define EMIT64(x) do { u64 _v = (u64)(x); EMIT(_v >> 32); EMIT(_v); } while (0)

// Typed accesses at arbitrary offsets: real halfword/word loads and stores on
// the (big-endian) SPU; the equivalent big-endian composition natively.
#if defined(__SPU__)
static inline u16 ld16(const u8* p) { return *(const u16*)p; }
static inline u32 ld32(const u8* p) { return *(const u32*)p; }
static inline void st16(u8* p, u16 v) { *(u16*)p = v; }
static inline void st32(u8* p, u32 v) { *(u32*)p = v; }
#else
static inline u16 ld16(const u8* p) { return (u16)(p[0] << 8 | p[1]); }
static inline u32 ld32(const u8* p) { return (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3]; }
static inline void st16(u8* p, u16 v) { p[0] = (u8)(v >> 8); p[1] = (u8)v; }
static inline void st32(u8* p, u32 v) { p[0] = (u8)(v >> 24); p[1] = (u8)(v >> 16); p[2] = (u8)(v >> 8); p[3] = (u8)v; }
#endif

static inline u32 fbits(float f) { union { float f; u32 u; } v; v.f = f; return v.u; }
static inline u64 dbits(double d) { union { double d; u64 u; } v; v.d = d; return v.u; }
