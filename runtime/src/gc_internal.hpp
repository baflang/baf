#pragma once

#include "baf_runtime.h"

#include <cstdint>

namespace baf_gc_detail __attribute__((visibility("hidden"))) {

constexpr uint64_t kSpanShift = 14;
constexpr uint64_t kSpanSize = 1ULL << kSpanShift; // 16 KiB
constexpr uintptr_t kSpanMask = ~static_cast<uintptr_t>(kSpanSize - 1);

constexpr uint64_t kNumSmallClasses = 10; // 8, 16, 32, ..., 4096
constexpr uint64_t kMaxSmallSingleBytes = 4096;
constexpr uint64_t kBitmapWords = 32; // 2048 bits covers max 1972 8-byte slots per 16 KiB span

struct alignas(16) SmallArrHdr {
    const BafTypeDesc* type;
    uint64_t elem_count;
};

static_assert(sizeof(SmallArrHdr) == 16, "SmallArrHdr must preserve 16-byte payload alignment");

constexpr uint64_t kMaxSmallArrayPayload = kMaxSmallSingleBytes - sizeof(SmallArrHdr);

struct GcSpan;

struct SpanBucket {
    const BafTypeDesc* type;
    GcSpan* partial_head;
    uint32_t slot_size;
    uint8_t slot_shift;
    bool has_ptrs;
    bool has_finalizer;
    bool is_array_bucket;
};

struct alignas(16) GcSpan {
    GcSpan* all_prev;
    GcSpan* all_next;
    GcSpan* partial_prev;
    GcSpan* partial_next;
    SpanBucket* bucket;
    const BafTypeDesc* type;
    void* free_list;
    uintptr_t data_base;
    uint32_t payload_bytes;
    uint32_t slot_size;
    uint16_t capacity;
    uint16_t live_count;
    uint16_t free_cursor;
    uint8_t slot_shift;
    bool is_array_span;
    bool has_ptrs;
    bool has_finalizer;
    bool in_partial;
    bool has_pointer_pair;
    int16_t single_ptr_offset;
    uint8_t sweep_state;
    uint64_t alloc_bits[kBitmapWords];
    uint64_t mark_bits[kBitmapWords];
    uint64_t sweep_epoch;
};

constexpr uint64_t kSpanDataOffset = (sizeof(GcSpan) + 15) & ~uint64_t(15);
static_assert((kSpanSize - kSpanDataOffset) / 8 <= kBitmapWords * 64,
              "kBitmapWords must cover all 8-byte slots in a 16 KiB span");

struct alignas(16) LargeObj {
    LargeObj* next;
    LargeObj* address_left;
    LargeObj* address_right;
    const BafTypeDesc* type;
    uint64_t elem_count;
    uint64_t payload_bytes;
    uint64_t mmap_bytes;
    uint64_t marked;
};

static_assert(sizeof(LargeObj) % 16 == 0, "LargeObj must preserve 16-byte payload alignment");

constexpr uint64_t kMaxLargeCachePages = 64; // Up to 256 KiB
constexpr uint64_t kMaxLargeCacheTotalBytes = 8 * 1024 * 1024;

extern uint8_t g_fast_slot_shift;
extern GcSpan* g_all_spans;
extern LargeObj* g_large_objects;
extern LargeObj* g_large_cache_bins[kMaxLargeCachePages + 1];
extern uint64_t g_large_cache_bytes;
extern uint64_t g_thread_large_cache_bytes;
extern uint64_t g_live_objects;
extern uint64_t g_bytes_allocated;
extern BafGcCycleStats g_last_cycle;
extern uint64_t g_sweep_epoch;
extern bool g_recruit_idle_markers;

constexpr uint64_t kThreadObjCacheSlots = 8;
constexpr uint64_t kMaxThreadLargeCachePages = 32;
constexpr uint64_t kMaxThreadLargeCacheBytes = 2 * 1024 * 1024;

struct ThreadGcCache {
    const BafTypeDesc* obj_descs[kThreadObjCacheSlots];
    GcSpan* obj_spans[kThreadObjCacheSlots];
    uint32_t obj_next_evict;
    GcSpan* noscan_arr_spans[kNumSmallClasses];
    GcSpan* scan_arr_spans[kNumSmallClasses];
    LargeObj* large_cache_bins[kMaxThreadLargeCachePages + 1];
    uint64_t large_cache_bytes;
    LargeObj* pending_large_head;
    LargeObj* pending_large_tail;
    uint64_t pending_objs;
    uint64_t pending_bytes;
    uint64_t budget_bytes;
};

void flush_thread_cache_for_gc(ThreadGcCache* cache);
void flush_thread_cache(ThreadGcCache* cache);
void shutdown_task_resources();

constexpr uint64_t kRetiredMappingBatchBytes = 1024 * 1024;
void retire_mapping(void* addr, uint64_t bytes);
bool release_retired_mappings(uint64_t budget = kRetiredMappingBatchBytes);
uint64_t retired_mapping_bytes();

// The collector reads the address tree while the world is stopped. The allocator
// publishes pending objects and changes the tree under the heap lock.
void index_large_object(LargeObj* obj);
void maybe_activate_persistent_index();
void prepare_large_index_for_mark();
void unindex_large_object(LargeObj* obj);
LargeObj* find_large_object(uintptr_t addr);
void clear_large_object_index();
uint64_t active_large_count();

// Track storage freed by a GC object's finalizer. Resizing must not collect.
void resize_external_allocation(uint64_t old_bytes, uint64_t new_bytes);
void poll_external_allocation_pressure();

void panic_gc(const char* msg, int64_t val, bool has_val);

SpanBucket* get_type_bucket(const BafTypeDesc* desc);
SpanBucket* get_array_bucket(const BafTypeDesc* elem_desc, uint64_t total_bytes);
GcSpan* create_span_for_bucket(SpanBucket* bucket);
GcSpan* find_span_by_base(uintptr_t base);
void link_partial_span(GcSpan* span);
void unlink_partial_span(GcSpan* span);
void release_span(GcSpan* span);
uint64_t active_span_count();
void shrink_span_table();
void shutdown_spans();
void shutdown_span_tables();

void collect_heap(bool lazy_sweep);
bool has_pending_sweep();
void sweep_pending_objects(uint64_t limit);
GcSpan* sweep_partial_span(SpanBucket* bucket, uint64_t limit);
bool assist_sweep();
void shutdown_mark_stack();
void mark_task_roots(BafGcMarkCb mark, void* ctx);

inline uint64_t align_up_page(uint64_t n) {
    constexpr uint64_t kPage = 4096;
    if (n == 0) {
        return kPage;
    }
    return (n + kPage - 1) & ~(kPage - 1);
}

inline bool type_has_ptrs(const BafTypeDesc* desc) {
    if (desc == nullptr) {
        return false;
    }
    return desc->trace_fn != nullptr || (desc->ptr_count > 0 && desc->ptr_offsets != nullptr);
}

inline void set_bit(uint64_t* bits, uint32_t idx) {
    bits[idx >> 6] |= (1ULL << (idx & 63));
}

inline bool span_has_free(const GcSpan* s) {
    return s->free_list != nullptr || s->free_cursor < s->capacity;
}

inline void zero_fast(void* ptr, uint64_t bytes) {
    if (bytes == 0) {
        return;
    }
    if (bytes <= 16) {
        auto* p = static_cast<uint64_t*>(ptr);
        p[0] = 0;
        if (bytes > 8) {
            p[1] = 0;
        }
        return;
    }
    baf_rt_memset(ptr, 0, bytes);
}

} // namespace baf_gc_detail
