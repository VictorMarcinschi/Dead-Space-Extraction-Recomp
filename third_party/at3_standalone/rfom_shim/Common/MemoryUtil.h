// Stand-in for PPSSPP's Common/MemoryUtil.h: the two functions the decoder's mem.cpp uses.
#pragma once
#include <cstddef>
#include <malloc.h>
inline void* AllocateAlignedMemory(size_t size, size_t alignment) { return _aligned_malloc(size, alignment); }
inline void FreeAlignedMemory(void* ptr) { _aligned_free(ptr); }
