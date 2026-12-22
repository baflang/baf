#include "baf_runtime.h"

#include <cstddef>
#include <cstdint>

extern "C" {

__attribute__((weak)) void* memcpy(void* dst, const void* src, size_t n) {
    return baf_rt_memcpy(dst, src, static_cast<uint64_t>(n));
}

__attribute__((weak)) void* memmove(void* dst, const void* src, size_t n) {
    return baf_rt_memmove(dst, src, static_cast<uint64_t>(n));
}

__attribute__((weak)) void* memset(void* dst, int c, size_t n) {
    return baf_rt_memset(dst, c, static_cast<uint64_t>(n));
}

__attribute__((weak)) int memcmp(const void* a, const void* b, size_t n) {
    return baf_rt_memcmp(a, b, static_cast<uint64_t>(n));
}

} // extern "C"
