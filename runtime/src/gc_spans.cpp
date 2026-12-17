#include "gc_internal.hpp"

namespace baf_gc_detail {

GcSpan* g_all_spans = nullptr;
uintptr_t* g_page_root[1ULL << kPageRootBits] = {};

namespace {

constexpr uint64_t kMaxCachedEmptySpans = 512;         // 8 MiB empty span reuse cache
constexpr uint64_t kTypeTableInitCap = 64;

struct TypeBucketEntry {
    const BafTypeDesc* key;
    SpanBucket* val;
};

GcSpan* g_empty_span_cache = nullptr;
uint64_t g_empty_span_count = 0;

uint64_t g_span_count = 0;

TypeBucketEntry* g_type_table = nullptr;
uint64_t g_type_cap = 0;
uint64_t g_type_len = 0;
const BafTypeDesc* g_last_type_desc = nullptr;
SpanBucket* g_last_type_bucket = nullptr;

SpanBucket g_noscan_array_buckets[kNumSmallClasses] = {};
SpanBucket g_scan_array_buckets[kNumSmallClasses] = {};
bool g_array_buckets_init = false;

GcSpan* mmap_aligned_span() {
    void* p = baf_sys_mmap(kSpanSize * 2);
    if (p == nullptr) {
        panic_gc("panic: out of memory allocating GC span", 0, false);
    }
    const uintptr_t raw = reinterpret_cast<uintptr_t>(p);
    const uintptr_t aligned = (raw + kSpanSize - 1) & kSpanMask;
    if (aligned > raw) {
        baf_sys_munmap(p, aligned - raw);
    }
    const uintptr_t tail = (raw + kSpanSize * 2) - (aligned + kSpanSize);
    if (tail > 0) {
        baf_sys_munmap(reinterpret_cast<void*>(aligned + kSpanSize), tail);
    }
    return reinterpret_cast<GcSpan*>(aligned);
}

GcSpan* acquire_empty_span(bool zero_data) {
    if (g_empty_span_cache != nullptr) {
        GcSpan* s = g_empty_span_cache;
        g_empty_span_cache = s->all_next;
        --g_empty_span_count;
        baf_rt_memset(s, 0, zero_data ? kSpanSize : sizeof(GcSpan));
        return s;
    }
    return mmap_aligned_span();
}

void release_empty_span(GcSpan* s) {
    if (g_empty_span_count < kMaxCachedEmptySpans) {
        s->all_next = g_empty_span_cache;
        g_empty_span_cache = s;
        ++g_empty_span_count;
    } else {
        retire_mapping(s, kSpanSize);
    }
}

// --- Size-Class & Type Bucket Lookup ---

inline uint8_t compute_slot_shift(uint64_t need_bytes, uint8_t min_shift) {
    uint8_t shift = min_shift;
    uint64_t sz = 1ULL << shift;
    while (sz < need_bytes) {
        sz <<= 1;
        ++shift;
    }
    return shift;
}

inline uint64_t hash_type_ptr(const BafTypeDesc* desc) {
    const uintptr_t v = reinterpret_cast<uintptr_t>(desc);
    uint64_t x = static_cast<uint64_t>(v >> 3) * 11400714819323198485ULL;
    return x ^ (x >> 33);
}

void type_table_rehash(uint64_t new_cap) {
    TypeBucketEntry* old_table = g_type_table;
    const uint64_t old_cap = g_type_cap;

    g_type_table = static_cast<TypeBucketEntry*>(baf_sys_mmap(align_up_page(new_cap * sizeof(TypeBucketEntry))));
    if (g_type_table == nullptr) {
        panic_gc("panic: out of memory in GC type bucket table", 0, false);
    }
    g_type_cap = new_cap;
    g_type_len = 0;

    const uint64_t mask = new_cap - 1;
    for (uint64_t i = 0; i < old_cap; ++i) {
        if (old_table[i].val != nullptr) {
            uint64_t idx = hash_type_ptr(old_table[i].key) & mask;
            while (g_type_table[idx].val != nullptr) {
                idx = (idx + 1) & mask;
            }
            g_type_table[idx] = old_table[i];
            ++g_type_len;
        }
    }
    if (old_table != nullptr) {
        baf_sys_munmap(old_table, align_up_page(old_cap * sizeof(TypeBucketEntry)));
    }
}

void link_all_span(GcSpan* s) {
    s->all_prev = nullptr;
    s->all_next = g_all_spans;
    if (g_all_spans != nullptr) {
        g_all_spans->all_prev = s;
    }
    g_all_spans = s;
}

void unlink_all_span(GcSpan* s) {
    if (s->all_prev != nullptr) {
        s->all_prev->all_next = s->all_next;
    } else if (g_all_spans == s) {
        g_all_spans = s->all_next;
    }
    if (s->all_next != nullptr) {
        s->all_next->all_prev = s->all_prev;
    }
    s->all_prev = nullptr;
    s->all_next = nullptr;
}

} // namespace

void publish_pages(const void* start, uint64_t bytes, uintptr_t entry) {
    uintptr_t page = reinterpret_cast<uintptr_t>(start) >> kPageShift;
    const uintptr_t end = page + (bytes >> kPageShift);
    while (page < end) {
        uintptr_t** root = &g_page_root[page >> kPageLeafBits];
        uintptr_t* leaf = __atomic_load_n(root, __ATOMIC_ACQUIRE);
        if (leaf == nullptr) {
            constexpr uint64_t kLeafBytes = sizeof(uintptr_t) << kPageLeafBits;
            auto* fresh = static_cast<uintptr_t*>(baf_sys_mmap(kLeafBytes));
            if (fresh == nullptr) {
                panic_gc("panic: out of memory in GC page directory", 0, false);
            }
            if (__atomic_compare_exchange_n(root, &leaf, fresh, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                leaf = fresh;
            } else {
                baf_sys_munmap(fresh, kLeafBytes);
            }
        }
        do {
            __atomic_store_n(&leaf[page & ((1ULL << kPageLeafBits) - 1)], entry, __ATOMIC_RELEASE);
            ++page;
        } while (page < end && (page & ((1ULL << kPageLeafBits) - 1)) != 0);
    }
}

void clear_page_directory() {
    for (uintptr_t*& leaf : g_page_root) {
        if (leaf != nullptr) {
            baf_sys_munmap(leaf, sizeof(uintptr_t) << kPageLeafBits);
            leaf = nullptr;
        }
    }
}

SpanBucket* get_type_bucket(const BafTypeDesc* desc) {
    if (g_last_type_bucket != nullptr && desc == g_last_type_desc) {
        return g_last_type_bucket;
    }
    if (g_type_cap == 0) {
        type_table_rehash(kTypeTableInitCap);
    } else if ((g_type_len + 1) * 10 >= g_type_cap * 7) {
        type_table_rehash(g_type_cap * 2);
    }

    const uint64_t mask = g_type_cap - 1;
    uint64_t idx = hash_type_ptr(desc) & mask;
    while (g_type_table[idx].val != nullptr) {
        if (g_type_table[idx].key == desc) {
            g_last_type_desc = desc;
            g_last_type_bucket = g_type_table[idx].val;
            return g_last_type_bucket;
        }
        idx = (idx + 1) & mask;
    }

    auto* b = static_cast<SpanBucket*>(baf_os_alloc(sizeof(SpanBucket)));
    if (b == nullptr) {
        panic_gc("panic: out of memory allocating GC span bucket", 0, false);
    }
    const uint64_t need = (desc != nullptr && desc->size > 0) ? desc->size : 1;
    const uint8_t shift = compute_slot_shift(need, 3);
    b->type = desc;
    b->partial_head = nullptr;
    b->slot_size = static_cast<uint32_t>(1ULL << shift);
    b->slot_shift = shift;
    b->has_ptrs = type_has_ptrs(desc);
    b->has_finalizer = (desc != nullptr && desc->finalize_fn != nullptr);
    b->is_array_bucket = false;

    g_type_table[idx] = TypeBucketEntry{desc, b};
    ++g_type_len;
    g_last_type_desc = desc;
    g_last_type_bucket = b;
    return b;
}

SpanBucket* get_array_bucket(const BafTypeDesc* elem_desc, uint64_t total_bytes) {
    if (!g_array_buckets_init) {
        for (uint64_t i = 0; i < kNumSmallClasses; ++i) {
            const uint8_t shift = static_cast<uint8_t>(3 + i);
            g_noscan_array_buckets[i] = SpanBucket{
                nullptr,
                nullptr,
                static_cast<uint32_t>(1ULL << shift),
                shift,
                false,
                false,
                true,
            };
            g_scan_array_buckets[i] = SpanBucket{
                nullptr,
                nullptr,
                static_cast<uint32_t>(1ULL << shift),
                shift,
                true,
                true,
                true,
            };
        }
        g_array_buckets_init = true;
    }
    const uint64_t need = sizeof(SmallArrHdr) + (total_bytes > 0 ? total_bytes : 1);
    const uint8_t shift = compute_slot_shift(need, 4);
    const bool noscan = !type_has_ptrs(elem_desc) && (elem_desc == nullptr || elem_desc->finalize_fn == nullptr);
    return noscan ? &g_noscan_array_buckets[shift - 3] : &g_scan_array_buckets[shift - 3];
}

void link_partial_span(GcSpan* s) {
    if (s->in_partial) {
        return;
    }
    SpanBucket* b = s->bucket;
    s->partial_prev = nullptr;
    s->partial_next = b->partial_head;
    if (b->partial_head != nullptr) {
        b->partial_head->partial_prev = s;
    }
    b->partial_head = s;
    s->in_partial = true;
}

void unlink_partial_span(GcSpan* s) {
    if (!s->in_partial) {
        return;
    }
    SpanBucket* b = s->bucket;
    if (s->partial_prev != nullptr) {
        s->partial_prev->partial_next = s->partial_next;
    } else if (b->partial_head == s) {
        b->partial_head = s->partial_next;
    }
    if (s->partial_next != nullptr) {
        s->partial_next->partial_prev = s->partial_prev;
    }
    s->partial_prev = nullptr;
    s->partial_next = nullptr;
    s->in_partial = false;
}

GcSpan* create_span_for_bucket(SpanBucket* b) {
    const bool zero_data = (!b->is_array_bucket || b->has_ptrs || b->has_finalizer);
    GcSpan* s = acquire_empty_span(zero_data);
    s->bucket = b;
    s->type = b->type;
    s->data_base = reinterpret_cast<uintptr_t>(s) + kSpanDataOffset;
    s->payload_bytes = (!b->is_array_bucket && b->type != nullptr) ? static_cast<uint32_t>(b->type->size) : 0;
    s->slot_size = b->slot_size;
    s->slot_shift = b->slot_shift;
    s->capacity = static_cast<uint16_t>((kSpanSize - kSpanDataOffset) >> b->slot_shift);
    s->is_array_span = b->is_array_bucket;
    s->has_ptrs = b->has_ptrs;
    s->has_finalizer = b->has_finalizer;
    s->sweep_epoch = g_sweep_epoch;
    s->birth_epoch = g_alloc_epoch;
    const BafTypeDesc* desc = b->type;
    s->has_pointer_pair = !b->is_array_bucket && desc != nullptr && desc->trace_fn == nullptr &&
                          desc->ptr_count == 2 && desc->ptr_offsets != nullptr &&
                          desc->ptr_offsets[0] == 0 && desc->ptr_offsets[1] == sizeof(void*);
    s->single_ptr_offset = (!b->is_array_bucket && desc != nullptr && desc->trace_fn == nullptr &&
                            desc->ptr_count == 1 && desc->ptr_offsets != nullptr &&
                            desc->ptr_offsets[0] <= 32767)
                               ? static_cast<int16_t>(desc->ptr_offsets[0])
                               : -1;

    link_all_span(s);
    publish_pages(s, kSpanSize, reinterpret_cast<uintptr_t>(s));
    ++g_span_count;
    link_partial_span(s);
    return s;
}

void release_span(GcSpan* span) {
    unlink_partial_span(span);
    unlink_all_span(span);
    publish_pages(span, kSpanSize, 0);
    --g_span_count;
    release_empty_span(span);
}

uint64_t active_span_count() {
    return g_span_count;
}

void shutdown_spans() {
    GcSpan* span = g_all_spans;
    while (span != nullptr) {
        GcSpan* next = span->all_next;
        const uint32_t words = (static_cast<uint32_t>(span->free_cursor) + 63U) >> 6;
        if (span->has_finalizer) {
            for (uint32_t w = 0; w < words; ++w) {
                uint64_t live = span->alloc_bits[w];
                while (live != 0) {
                    const uint32_t bit = static_cast<uint32_t>(__builtin_ctzll(live));
                    live &= live - 1;
                    const uint32_t slot = (w << 6) + bit;
                    const uintptr_t slot_addr = span->data_base + (static_cast<uintptr_t>(slot) << span->slot_shift);
                    if (!span->is_array_span) {
                        span->type->finalize_fn(reinterpret_cast<void*>(slot_addr));
                    } else {
                        auto* ah = reinterpret_cast<SmallArrHdr*>(slot_addr);
                        if (ah->type != nullptr && ah->type->finalize_fn != nullptr) {
                            ah->type->finalize_fn(reinterpret_cast<void*>(ah + 1));
                        }
                    }
                }
            }
        }
        baf_sys_munmap(span, kSpanSize);
        span = next;
    }
    g_all_spans = nullptr;

    while (g_empty_span_cache != nullptr) {
        GcSpan* next = g_empty_span_cache->all_next;
        baf_sys_munmap(g_empty_span_cache, kSpanSize);
        g_empty_span_cache = next;
    }
    g_empty_span_count = 0;
}

void shutdown_span_tables() {
    clear_page_directory();
    g_span_count = 0;

    if (g_type_table != nullptr) {
        for (uint64_t i = 0; i < g_type_cap; ++i) {
            if (g_type_table[i].val != nullptr) {
                baf_os_free(g_type_table[i].val);
            }
        }
        baf_sys_munmap(g_type_table, align_up_page(g_type_cap * sizeof(TypeBucketEntry)));
        g_type_table = nullptr;
    }
    g_type_cap = 0;
    g_type_len = 0;
    g_last_type_desc = nullptr;
    g_last_type_bucket = nullptr;

    for (uint64_t i = 0; i < kNumSmallClasses; ++i) {
        g_noscan_array_buckets[i] = SpanBucket{};
        g_scan_array_buckets[i] = SpanBucket{};
    }
    g_array_buckets_init = false;
}

} // namespace baf_gc_detail
