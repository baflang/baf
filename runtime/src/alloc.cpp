#include "baf_runtime.h"
#include "thread_internal.hpp"

#include <cstdint>

namespace {

constexpr uint64_t kNumClasses = 10;
constexpr uint64_t kLargeClass = 0xFFFFFFFFULL;
constexpr uint64_t kSlabBytes = 65536;
constexpr uint64_t kPageSize = 4096;

constexpr uint64_t kClassSizes[kNumClasses] = {
    32, 64, 128, 256, 512, 1024, 2048, 4096, 8192, 16384
};

struct alignas(16) AllocHdr {
    uint64_t class_idx;
    uint64_t alloc_size;
};

static_assert(sizeof(AllocHdr) == 16, "AllocHdr must be 16 bytes for payload alignment");

struct FreeNode {
    FreeNode* next;
};

FreeNode* g_freelists[kNumClasses] = {};
baf_thread_detail::Mutex slab_mutex;

uint64_t align_up(uint64_t n, uint64_t align) {
    return (n + align - 1) & ~(align - 1);
}

uint64_t find_class(uint64_t size) {
    for (uint64_t i = 0; i < kNumClasses; ++i) {
        if (size <= kClassSizes[i]) {
            return i;
        }
    }
    return kLargeClass;
}

bool refill_slab(uint64_t cls) {
    const uint64_t block_stride = sizeof(AllocHdr) + kClassSizes[cls];
    const uint64_t map_bytes = (block_stride * 4 > kSlabBytes)
                                   ? align_up(block_stride * 4, kPageSize)
                                   : kSlabBytes;
    auto* base = static_cast<uint8_t*>(baf_sys_mmap(map_bytes));
    if (base == nullptr) {
        return false;
    }
    const uint64_t count = map_bytes / block_stride;
    for (uint64_t i = 0; i < count; ++i) {
        auto* hdr = reinterpret_cast<AllocHdr*>(base + i * block_stride);
        hdr->class_idx = cls;
        hdr->alloc_size = kClassSizes[cls];
        auto* node = reinterpret_cast<FreeNode*>(hdr + 1);
        node->next = g_freelists[cls];
        g_freelists[cls] = node;
    }
    return true;
}

} // namespace

extern "C" {

void* baf_os_alloc(uint64_t size) {
    if (size == 0) {
        size = 1;
    }
    const uint64_t cls = find_class(size);
    if (cls == kLargeClass) {
        const uint64_t total = align_up(sizeof(AllocHdr) + size, kPageSize);
        auto* hdr = static_cast<AllocHdr*>(baf_sys_mmap(total));
        if (hdr == nullptr) {
            return nullptr;
        }
        hdr->class_idx = kLargeClass;
        hdr->alloc_size = total;
        return hdr + 1;
    }

    baf_thread_detail::Lock lock(slab_mutex, baf_rt_threaded);
    if (g_freelists[cls] == nullptr) {
        if (!refill_slab(cls)) {
            return nullptr;
        }
    }
    FreeNode* node = g_freelists[cls];
    g_freelists[cls] = node->next;
    baf_rt_memset(node, 0, size);
    return node;
}

void baf_os_free(void* ptr) {
    if (ptr == nullptr) {
        return;
    }
    auto* hdr = reinterpret_cast<AllocHdr*>(ptr) - 1;
    if (hdr->class_idx < kNumClasses) {
        baf_thread_detail::Lock lock(slab_mutex, baf_rt_threaded);
        auto* node = static_cast<FreeNode*>(ptr);
        node->next = g_freelists[hdr->class_idx];
        g_freelists[hdr->class_idx] = node;
    } else {
        baf_sys_munmap(hdr, hdr->alloc_size);
    }
}

} // extern "C"
