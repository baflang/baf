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
    bool in_partial;
    bool has_pointer_pair;
    int16_t single_ptr_offset;
    uint8_t sweep_state;
    uint64_t alloc_bits[kBitmapWords];
    uint64_t mark_bits[kBitmapWords];
    uint64_t sweep_epoch;
    uint64_t birth_epoch;
#ifdef BAF_GC_VERIFY
    uint64_t seen_bits[kBitmapWords];
#endif
};

constexpr uint64_t kSpanDataOffset = (sizeof(GcSpan) + 15) & ~uint64_t(15);
static_assert((kSpanSize - kSpanDataOffset) / 8 <= kBitmapWords * 64,
              "kBitmapWords must cover all 8-byte slots in a 16 KiB span");

struct alignas(16) LargeObj {
    LargeObj* next;
    const BafTypeDesc* type;
    uint64_t elem_count;
    uint64_t payload_bytes;
    uint64_t mmap_bytes;
    uint64_t marked;
    uint64_t birth_epoch;
    uint64_t reserved;
};

static_assert(sizeof(LargeObj) % 16 == 0, "LargeObj must preserve 16-byte payload alignment");

constexpr uint64_t kMaxLargeCachePages = 64; // Up to 256 KiB
// Freed large mappings and empty spans are cached for reuse, up to the heap
// goal's headroom, within these bounds.
constexpr uint64_t kMaxLargeCacheTotalBytes = 16 * 1024 * 1024;
constexpr uint64_t kMaxEmptySpanCacheBytes = 8 * 1024 * 1024;
constexpr uint64_t kMinCacheBytes = 1024 * 1024;
constexpr uint64_t kCacheHeadroomFactor = 3;
extern uint64_t g_large_cache_cap;
extern uint64_t g_span_cache_cap;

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

// Advances when a mark phase opens. During that phase and the sweep after it,
// storage born in the current epoch is live: the collector neither traces nor
// reclaims it, and tasks allocate only from it. Older spans therefore keep a
// fixed shape while background threads read them.
extern uint64_t g_alloc_epoch;

constexpr uint64_t kThreadObjCacheSlots = 8;
constexpr uint64_t kMaxThreadLargeCachePages = 32;
constexpr uint64_t kMaxThreadLargeCacheBytes = 2 * 1024 * 1024;

struct MarkItem {
    void* owner;
    uint32_t slot;
    uint32_t is_large;
};

constexpr uint32_t kMarkChunkCap = 128;

// Objects a task shaded while overwriting references to them.
struct ShadeBuffer {
    uint32_t count;
    MarkItem items[kMarkChunkCap];
};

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
    ShadeBuffer shaded;
};

void flush_thread_cache_for_gc(ThreadGcCache* cache);
void flush_thread_cache(ThreadGcCache* cache);
void shutdown_task_resources();

constexpr uint64_t kRetiredMappingBatchBytes = 1024 * 1024;
void retire_mapping(void* addr, uint64_t bytes);
bool has_retired_mappings();
bool release_retired_mappings(uint64_t budget = kRetiredMappingBatchBytes);
uint64_t retired_mapping_bytes();

// --- Page directory ---
//
// Maps every 4 KiB page of the heap to its span or large object. Entries are
// published before an object can be referenced and removed only by the sweeper,
// which never overlaps a mark phase, so readers need no lock.

constexpr uint64_t kPageShift = 12;
constexpr uint64_t kAddressBits = 48;
constexpr uint64_t kPageLeafBits = 18; // One leaf covers 1 GiB.
constexpr uint64_t kPageRootBits = kAddressBits - kPageShift - kPageLeafBits;
constexpr uintptr_t kLargeEntryTag = 1;

extern uintptr_t* g_page_root[1ULL << kPageRootBits];

void publish_pages(const void* start, uint64_t bytes, uintptr_t entry);
void clear_page_directory();

inline void publish_large_object(LargeObj* obj) {
    publish_pages(obj, obj->mmap_bytes, reinterpret_cast<uintptr_t>(obj) | kLargeEntryTag);
}

inline uintptr_t find_page(uintptr_t addr) {
    if (__builtin_expect((addr >> kAddressBits) != 0, 0)) {
        return 0;
    }
    const uintptr_t* leaf = __atomic_load_n(&g_page_root[addr >> (kPageShift + kPageLeafBits)], __ATOMIC_ACQUIRE);
    if (leaf == nullptr) {
        return 0;
    }
    return __atomic_load_n(&leaf[(addr >> kPageShift) & ((1ULL << kPageLeafBits) - 1)], __ATOMIC_ACQUIRE);
}

extern uint64_t g_large_count;
extern uint64_t g_large_mapped_bytes; // Mapped bytes of large objects in use.
uint64_t active_large_count();

void panic_gc(const char* msg, int64_t val, bool has_val);

SpanBucket* get_type_bucket(const BafTypeDesc* desc);
SpanBucket* get_array_bucket(const BafTypeDesc* elem_desc, uint64_t total_bytes);
GcSpan* create_span_for_bucket(SpanBucket* bucket);
void link_partial_span(GcSpan* span);
void unlink_partial_span(GcSpan* span);
void release_span(GcSpan* span);
uint64_t active_span_count();
uint64_t empty_span_cache_bytes();
void trim_empty_span_cache();
uint64_t span_table_bytes();

// Settings (gc_settings.cpp).
constexpr int64_t kGoalOff = -1;
// Copies the value of an environment variable into out, NUL-terminated.
// Returns its length, -1 when unset, or -2 when cap is too small.
int64_t read_env(const char* key, char* out, int64_t cap);
bool parse_goal_percent(const char* s, int64_t* out);
bool parse_byte_size(const char* s, uint64_t* out);
void warn_setting(const char* key, const char* value);

// Footprint snapshots (gc_footprint.cpp). The caller holds the heap with the
// world stopped and fast allocation synced. at_close reads the marks of the
// cycle that is closing, so it must run before sweeping starts.
void collect_footprint(BafGcFootprint* out, bool at_close);
void record_cycle_footprint(uint64_t collection, uint64_t goal);
void report_footprint_at_exit(const BafGcFootprint& at_exit);
bool footprint_report_enabled();
void shutdown_spans();
void shutdown_span_tables();

void start_lazy_sweep();
void reset_sweep();
bool has_pending_sweep();
void sweep_pending_objects(uint64_t limit);
GcSpan* sweep_partial_span(SpanBucket* bucket, uint64_t limit);
bool assist_sweep();
void mark_task_roots(BafGcMarkCb mark, void* ctx);

inline uint64_t align_up_page(uint64_t n) {
    constexpr uint64_t kPage = 4096;
    if (n == 0) {
        return kPage;
    }
    return (n + kPage - 1) & ~(kPage - 1);
}

inline bool type_has_ptrs(const BafTypeDesc* desc) {
    return desc != nullptr && desc->ptr_count > 0 && desc->ptr_offsets != nullptr;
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
