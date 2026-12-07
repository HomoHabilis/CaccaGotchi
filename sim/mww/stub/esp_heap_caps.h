// Simulator stand-in for ESP-IDF's heap_caps: plain aligned malloc.
#pragma once
#include <cstddef>
#include <cstdlib>
#define MALLOC_CAP_INTERNAL 1
#define MALLOC_CAP_SPIRAM 2
#define MALLOC_CAP_8BIT 4
inline void* heap_caps_aligned_alloc(size_t align, size_t size, int) {
    return aligned_alloc(align, (size + align - 1) / align * align);
}
inline void heap_caps_free(void* p) { free(p); }
