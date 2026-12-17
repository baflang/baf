#include "gc_internal.hpp"

namespace baf_gc_detail {

GcSpan* g_all_spans = nullptr;

namespace {

constexpr uint64_t kMaxCachedEmptySpans = 512;         // 8 MiB empty span reuse cache
constexpr uint64_t kSpanTableInitCap = 256;
constexpr uint64_t kTypeTableInitCap = 64;

constexpr uintptr_t kDirEmpty = 0;
constexpr uintptr_t kDirTombstone = 1;

struct TypeBucketEntry {
    const BafTypeDesc* key;
    SpanBucket* val;
};

GcSpan* g_empty_span_cache = nullptr;
uint64_t g_empty_span_count = 0;

uintptr_t* g_span_table = nullptr;
uint64_t g_span_cap = 0;
uint64_t g_span_len = 0;
uint64_t g_span_tombstones = 0;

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

// --- Span Directory (Open-Addressed Hash Set of Aligned Span Bases) ---

inline uint64_t hash_span_base(uintptr_t base) {
    uint64_t x = static_cast<uint64_t>(base >> kSpanShift) * 11400714819323198485ULL;
    return x ^ (x >> 33);
}

void span_table_rehash(uint64_t new_cap) {
    uintptr_t* old_table = g_span_table;
    const uint64_t old_cap = g_span_cap;

    const uint64_t map_bytes = align_up_page(new_cap * sizeof(uintptr_t));
    g_span_table = static_cast<uintptr_t*>(baf_sys_mmap(map_bytes));
    if (g_span_table == nullptr) {
        panic_gc("panic: out of memory in GC span directory", 0, false);
    }
    g_span_cap = new_cap;
    g_span_len = 0;
    g_span_tombstones = 0;

    const uint64_t mask = new_cap - 1;
    for (uint64_t i = 0; i < old_cap; ++i) {
        const uintptr_t entry = old_table[i];
        if (entry > kDirTombstone) {
            uint64_t idx = hash_span_base(entry) & mask;
            while (g_span_table[idx] != kDirEmpty) {
                idx = (idx + 1) & mask;
            }
            g_span_table[idx] = entry;
            ++g_span_len;
        }
    }
    if (old_table != nullptr) {
        baf_sys_munmap(old_table, align_up_page(old_cap * sizeof(uintptr_t)));
    }
}

void span_table_insert(GcSpan* span) {
    if (g_span_cap == 0) {
        span_table_rehash(kSpanTableInitCap);
    } else if ((g_span_len + g_span_tombstones + 1) * 10 >= g_span_cap * 7) {
        const uint64_t next_cap = (g_span_len * 2 >= g_span_cap) ? (g_span_cap * 2) : g_span_cap;
        span_table_rehash(next_cap > kSpanTableInitCap ? next_cap : kSpanTableInitCap);
    }

    const uintptr_t key = reinterpret_cast<uintptr_t>(span);
    const uint64_t mask = g_span_cap - 1;
    uint64_t idx = hash_span_base(key) & mask;
    uint64_t first_tomb = UINT64_MAX;
    for (uint64_t probe = 0; probe < g_span_cap; ++probe) {
        const uintptr_t entry = g_span_table[idx];
        if (entry == kDirEmpty) {
            const uint64_t ins = (first_tomb != UINT64_MAX) ? first_tomb : idx;
            if (g_span_table[ins] == kDirTombstone) {
                --g_span_tombstones;
            }
            g_span_table[ins] = key;
            ++g_span_len;
            return;
        }
        if (entry == kDirTombstone) {
            if (first_tomb == UINT64_MAX) {
                first_tomb = idx;
            }
        } else if (entry == key) {
            return;
        }
        idx = (idx + 1) & mask;
    }
}

void span_table_erase(GcSpan* span) {
    if (g_span_cap == 0 || g_span_len == 0) {
        return;
    }
    const uintptr_t key = reinterpret_cast<uintptr_t>(span);
    const uint64_t mask = g_span_cap - 1;
    uint64_t idx = hash_span_base(key) & mask;
    for (uint64_t probe = 0; probe < g_span_cap; ++probe) {
        const uintptr_t entry = g_span_table[idx];
        if (entry == kDirEmpty) {
            return;
        }
        if (entry == key) {
            g_span_table[idx] = kDirTombstone;
            --g_span_len;
            ++g_span_tombstones;
            return;
        }
        idx = (idx + 1) & mask;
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

GcSpan* find_span_by_base(uintptr_t base) {
    if (g_span_cap == 0 || g_span_len == 0 || base == 0) {
        return nullptr;
    }
    const uint64_t mask = g_span_cap - 1;
    uint64_t idx = hash_span_base(base) & mask;
    for (;;) {
        const uintptr_t entry = g_span_table[idx];
        if (entry == base) {
            return reinterpret_cast<GcSpan*>(base);
        }
        if (entry == kDirEmpty) {
            return nullptr;
        }
        idx = (idx + 1) & mask;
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
    span_table_insert(s);
    link_partial_span(s);
    return s;
}

void release_span(GcSpan* span) {
    unlink_partial_span(span);
    unlink_all_span(span);
    span_table_erase(span);
    release_empty_span(span);
}

uint64_t active_span_count() {
    return g_span_len;
}

void shrink_span_table() {
    if (g_span_cap > kSpanTableInitCap && g_span_len * 8 < g_span_cap) {
        uint64_t next_cap = g_span_cap;
        while (next_cap > kSpanTableInitCap && g_span_len * 4 < next_cap) {
            next_cap >>= 1;
        }
        span_table_rehash(next_cap);
    }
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
    if (g_span_table != nullptr) {
        baf_sys_munmap(g_span_table, align_up_page(g_span_cap * sizeof(uintptr_t)));
        g_span_table = nullptr;
    }
    g_span_cap = 0;
    g_span_len = 0;
    g_span_tombstones = 0;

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
