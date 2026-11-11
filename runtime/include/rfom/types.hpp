// Basic types and portable intrinsics shared by the runtime and generated code.
#pragma once
#include <cstdint>
#include <cstring>
#include <cstddef>

#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
#include <stdlib.h>
#define RFOM_FORCEINLINE __forceinline
#define RFOM_NOINLINE __declspec(noinline)
#define RFOM_LIKELY(x) (x)
#define RFOM_UNLIKELY(x) (x)
#else
#define RFOM_FORCEINLINE inline __attribute__((always_inline))
#define RFOM_NOINLINE __attribute__((noinline))
#define RFOM_LIKELY(x) __builtin_expect(!!(x), 1)
#define RFOM_UNLIKELY(x) __builtin_expect(!!(x), 0)
#endif

namespace rfom {

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using s8 = std::int8_t;
using s16 = std::int16_t;
using s32 = std::int32_t;
using s64 = std::int64_t;
using f32 = float;
using f64 = double;

RFOM_FORCEINLINE u16 bswap16(u16 v) {
#if defined(_MSC_VER) && !defined(__clang__)
    return _byteswap_ushort(v);
#else
    return __builtin_bswap16(v);
#endif
}
RFOM_FORCEINLINE u32 bswap32(u32 v) {
#if defined(_MSC_VER) && !defined(__clang__)
    return _byteswap_ulong(v);
#else
    return __builtin_bswap32(v);
#endif
}
RFOM_FORCEINLINE u64 bswap64(u64 v) {
#if defined(_MSC_VER) && !defined(__clang__)
    return _byteswap_uint64(v);
#else
    return __builtin_bswap64(v);
#endif
}

template <class To, class From>
RFOM_FORCEINLINE To bit_cast(const From& f) {
    static_assert(sizeof(To) == sizeof(From));
    To t;
    std::memcpy(&t, &f, sizeof(To));
    return t;
}

// Big-endian value readers for raw byte buffers (used by loaders/tools).
inline u16 read_be16(const void* p) { u16 v; std::memcpy(&v, p, 2); return bswap16(v); }
inline u32 read_be32(const void* p) { u32 v; std::memcpy(&v, p, 4); return bswap32(v); }
inline u64 read_be64(const void* p) { u64 v; std::memcpy(&v, p, 8); return bswap64(v); }
inline void write_be16(void* p, u16 v) { v = bswap16(v); std::memcpy(p, &v, 2); }
inline void write_be32(void* p, u32 v) { v = bswap32(v); std::memcpy(p, &v, 4); }
inline void write_be64(void* p, u64 v) { v = bswap64(v); std::memcpy(p, &v, 8); }

} // namespace rfom
