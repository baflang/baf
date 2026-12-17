#include "gc_internal.hpp"
#include "thread_internal.hpp"

namespace baf_gc_detail {

uint8_t g_fast_slot_shift = 0;

LargeObj* g_large_objects = nullptr;
LargeObj* g_large_cache_bins[kMaxLargeCachePages + 1] = {};
uint64_t g_large_cache_bytes = 0;
uint64_t g_thread_large_cache_bytes = 0;

uint64_t g_live_objects = 0;
uint64_t g_bytes_allocated = 0;

void panic_gc(const char* msg, int64_t val, bool has_val) {
    int64_t len = 0;
    while (msg[len] != '\0') {
        ++len;
    }
    if (len > 0) {
        (void)baf_sys_write(2, msg, len);
    }
    if (has_val) {
        char buf[32];
        int pos = 32;
        bool neg = val < 0;
        uint64_t mag = neg ? (static_cast<uint64_t>(-(val + 1)) + 1ULL) : static_cast<uint64_t>(val);
        do {
            buf[--pos] = static_cast<char>('0' + (mag % 10));
            mag /= 10;
        } while (mag > 0);
        if (neg) {
            buf[--pos] = '-';
        }
        (void)baf_sys_write(2, buf + pos, 32 - pos);
    }
    (void)baf_sys_write(2, "\n", 1);
    baf_sys_exit(1);
}

static inline void return_span_to_bucket(GcSpan* s) {
    if (s != nullptr && (s->free_list != nullptr || s->free_cursor < s->capacity)) {
        link_partial_span(s);
    }
}

static inline void flush_pending_large(ThreadGcCache* tc) {
    if (tc == nullptr || tc->pending_large_head == nullptr) {
        return;
    }
    tc->pending_large_tail->next = g_large_objects;
    g_large_objects = tc->pending_large_head;
    tc->pending_large_head = nullptr;
    tc->pending_large_tail = nullptr;
}

void flush_thread_cache_for_gc(ThreadGcCache* cache) {
    if (cache == nullptr) {
        return;
    }
    flush_pending_large(cache);
    g_live_objects += cache->pending_objs;
    g_bytes_allocated += cache->pending_bytes;
    __atomic_store_n(&cache->pending_objs, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&cache->pending_bytes, 0, __ATOMIC_RELAXED);
    cache->budget_bytes = 0;

    for (uint64_t i = 0; i < kThreadObjCacheSlots; ++i) {
        return_span_to_bucket(cache->obj_spans[i]);
        cache->obj_descs[i] = nullptr;
        cache->obj_spans[i] = nullptr;
    }
    cache->obj_next_evict = 0;
    for (uint64_t i = 0; i < kNumSmallClasses; ++i) {
        return_span_to_bucket(cache->noscan_arr_spans[i]);
        cache->noscan_arr_spans[i] = nullptr;
        return_span_to_bucket(cache->scan_arr_spans[i]);
        cache->scan_arr_spans[i] = nullptr;
    }
    g_thread_large_cache_bytes += cache->large_cache_bytes;
}

void flush_thread_cache(ThreadGcCache* cache) {
    if (cache == nullptr) {
        return;
    }
    flush_thread_cache_for_gc(cache);
    g_thread_large_cache_bytes =
        (g_thread_large_cache_bytes >= cache->large_cache_bytes)
            ? (g_thread_large_cache_bytes - cache->large_cache_bytes)
            : 0;
    for (uint64_t p = 1; p <= kMaxThreadLargeCachePages; ++p) {
        LargeObj* obj = cache->large_cache_bins[p];
        while (obj != nullptr) {
            LargeObj* next = obj->next;
            if (g_large_cache_bytes + obj->mmap_bytes <= kMaxLargeCacheTotalBytes) {
                obj->next = g_large_cache_bins[p];
                g_large_cache_bins[p] = obj;
                g_large_cache_bytes += obj->mmap_bytes;
            } else {
                baf_sys_munmap(obj, obj->mmap_bytes);
            }
            obj = next;
        }
        cache->large_cache_bins[p] = nullptr;
    }
    cache->large_cache_bytes = 0;
}

} // namespace baf_gc_detail

namespace {

using namespace baf_gc_detail;

constexpr uint64_t kMinThresholdBytes = 4 * 1024 * 1024; // 4 MiB
constexpr uint64_t kMinExternalThresholdBytes = 4 * 1024 * 1024; // 4 MiB
constexpr uint64_t kMaxThreadRefillBudget = kSpanSize * 64;

GcSpan* g_fast_span = nullptr;
uint16_t g_fast_start_cursor = 0;
uint32_t g_fast_payload_bytes = 0;

uint64_t g_collections = 0;
int64_t g_last_pause_ns = 0;
uint64_t g_gc_threshold = kMinThresholdBytes;
uint64_t g_reclaimed_objects = 0;
uint64_t g_reclaimed_bytes = 0;
uint64_t g_external_bytes = 0;
uint64_t g_external_threshold = kMinExternalThresholdBytes;
uint64_t g_external_total_allocs = 0;
uint64_t g_external_total_bytes = 0;

inline bool external_allocation_limit_reached() {
    const uint64_t bytes = __atomic_load_n(&g_external_bytes, __ATOMIC_RELAXED);
    const uint64_t threshold = __atomic_load_n(&g_external_threshold, __ATOMIC_RELAXED);
    return bytes >= threshold;
}

inline void set_bit_range(uint64_t* bits, uint32_t lo, uint32_t hi) {
    if (lo >= hi) {
        return;
    }
    const uint32_t w_lo = lo >> 6;
    const uint32_t w_hi = (hi - 1) >> 6;
    const uint64_t lo_mask = (~0ULL) << (lo & 63);
    const uint32_t hi_rem = hi & 63;
    const uint64_t hi_mask = (hi_rem == 0) ? (~0ULL) : ((1ULL << hi_rem) - 1ULL);
    if (w_lo == w_hi) {
        bits[w_lo] |= (lo_mask & hi_mask);
        return;
    }
    bits[w_lo] |= lo_mask;
    for (uint32_t w = w_lo + 1; w < w_hi; ++w) {
        bits[w] = ~0ULL;
    }
    bits[w_hi] |= hi_mask;
}

inline uint16_t fast_alloc_cursor(const GcSpan* span) {
    const uintptr_t cur_addr = reinterpret_cast<uintptr_t>(baf_gc_fast.cur);
    return static_cast<uint16_t>((cur_addr - span->data_base) >> g_fast_slot_shift);
}

inline void sync_fast_alloc() {
    GcSpan* s = g_fast_span;
    if (s == nullptr) {
        return;
    }
    const uint16_t new_cursor = fast_alloc_cursor(s);
    if (new_cursor > g_fast_start_cursor) {
        const uint16_t allocated = static_cast<uint16_t>(new_cursor - g_fast_start_cursor);
        set_bit_range(s->alloc_bits, g_fast_start_cursor, new_cursor);
        s->free_cursor = new_cursor;
        s->live_count = static_cast<uint16_t>(s->live_count + allocated);
        g_live_objects += allocated;
        g_bytes_allocated += static_cast<uint64_t>(allocated) * static_cast<uint64_t>(g_fast_payload_bytes);
        if (s->free_list == nullptr && s->free_cursor == s->capacity) {
            unlink_partial_span(s);
        }
    }
    g_fast_span = nullptr;
    baf_gc_fast.desc = nullptr;
    baf_gc_fast.cur = nullptr;
    baf_gc_fast.end = nullptr;
}

inline void flush_self_pending(ThreadGcCache* tc) {
    if (tc == nullptr) {
        return;
    }
    flush_pending_large(tc);
    if (tc->pending_objs == 0 && tc->pending_bytes == 0) {
        return;
    }
    g_live_objects += tc->pending_objs;
    g_bytes_allocated += tc->pending_bytes;
    __atomic_store_n(&tc->pending_objs, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&tc->pending_bytes, 0, __ATOMIC_RELAXED);
}

inline uint64_t compute_thread_budget() {
    if (g_bytes_allocated >= g_gc_threshold) {
        return 0;
    }
    const uint64_t rem = g_gc_threshold - g_bytes_allocated;
    uint64_t budget = rem / 2;
    if (budget > kMaxThreadRefillBudget) {
        budget = kMaxThreadRefillBudget;
    }
    return budget;
}

void collect_locked() {
    const int64_t pause_started = baf_time_monotonic_ns();
    baf_thread_detail::stop_world();
    sync_fast_alloc();
    g_thread_large_cache_bytes = 0;
    baf_thread_detail::for_each_thread_gc_cache(flush_thread_cache_for_gc);
    // Account for reclaimed storage once per collection, leaving allocation fast paths alone.
    const uint64_t objects_before = g_live_objects;
    const uint64_t bytes_before = g_bytes_allocated;
    (void)collect_heap();
    g_reclaimed_objects += objects_before - g_live_objects;
    g_reclaimed_bytes += bytes_before - g_bytes_allocated;
    const uint64_t doubled = g_bytes_allocated * 2;
    g_gc_threshold = (doubled > kMinThresholdBytes) ? doubled : kMinThresholdBytes;
    // Size the budgets independently so live backing tables cannot expand the managed heap budget.
    const uint64_t external_doubled = __atomic_load_n(&g_external_bytes, __ATOMIC_RELAXED) * 2;
    const uint64_t external_threshold = external_doubled > kMinExternalThresholdBytes
        ? external_doubled : kMinExternalThresholdBytes;
    __atomic_store_n(&g_external_threshold, external_threshold, __ATOMIC_RELAXED);
    ++g_collections;
    baf_thread_detail::resume_world();
    g_last_pause_ns = baf_time_monotonic_ns() - pause_started;
}

void* alloc_large_object_unlocked(const BafTypeDesc* desc, uint64_t elem_count, uint64_t total_bytes,
                                  uint64_t alloc_payload, bool zero_payload) {
    const uint64_t mmap_bytes = align_up_page(sizeof(LargeObj) + alloc_payload);
    const uint64_t pages = mmap_bytes >> 12;

    if (baf_rt_threaded && pages >= 1 && pages <= kMaxThreadLargeCachePages) {
        ThreadGcCache* tc = baf_thread_detail::current_gc_cache();
        if (__builtin_expect(!baf_thread_detail::stop_requested() &&
                             tc->pending_bytes + alloc_payload < tc->budget_bytes &&
                             tc->large_cache_bins[pages] != nullptr, 1)) {
            LargeObj* obj = tc->large_cache_bins[pages];
            tc->large_cache_bins[pages] = obj->next;
            tc->large_cache_bytes -= obj->mmap_bytes;
            if (zero_payload || type_has_ptrs(desc)) {
                baf_rt_memset(obj + 1, 0, alloc_payload);
            }
            obj->type = desc;
            obj->elem_count = elem_count;
            obj->payload_bytes = total_bytes;
            obj->marked = 0;
            obj->next = tc->pending_large_head;
            tc->pending_large_head = obj;
            if (tc->pending_large_tail == nullptr) {
                tc->pending_large_tail = obj;
            }
            __atomic_store_n(&tc->pending_objs, tc->pending_objs + 1, __ATOMIC_RELAXED);
            __atomic_store_n(&tc->pending_bytes, tc->pending_bytes + total_bytes, __ATOMIC_RELAXED);
            return obj + 1;
        }
    }

    LargeObj* obj = nullptr;
    ThreadGcCache* tc = nullptr;
    {
        baf_thread_detail::HeapAccess access;
        tc = baf_rt_threaded ? baf_thread_detail::current_gc_cache() : nullptr;
        if (tc != nullptr) {
            flush_self_pending(tc);
        }
        sync_fast_alloc();

        if (g_bytes_allocated + alloc_payload >= g_gc_threshold || external_allocation_limit_reached()) {
            collect_locked();
        }

        if (pages >= 1 && pages <= kMaxLargeCachePages && g_large_cache_bins[pages] != nullptr) {
            obj = g_large_cache_bins[pages];
            g_large_cache_bins[pages] = obj->next;
            g_large_cache_bytes -= obj->mmap_bytes;
            if (tc != nullptr && pages <= kMaxThreadLargeCachePages) {
                for (int n = 0; n < 8 && g_large_cache_bins[pages] != nullptr; ++n) {
                    LargeObj* extra = g_large_cache_bins[pages];
                    if (tc->large_cache_bytes + extra->mmap_bytes > kMaxThreadLargeCacheBytes) {
                        break;
                    }
                    g_large_cache_bins[pages] = extra->next;
                    g_large_cache_bytes -= extra->mmap_bytes;
                    extra->next = tc->large_cache_bins[pages];
                    tc->large_cache_bins[pages] = extra;
                    tc->large_cache_bytes += extra->mmap_bytes;
                }
            }
        }
        if (tc != nullptr) {
            tc->budget_bytes = compute_thread_budget();
        }
    }

    if (obj == nullptr) {
        obj = static_cast<LargeObj*>(baf_sys_mmap(mmap_bytes));
        if (obj == nullptr) {
            panic_gc("panic: out of memory allocating large GC object", 0, false);
        }
        obj->mmap_bytes = mmap_bytes;
    } else if (zero_payload || type_has_ptrs(desc)) {
        baf_rt_memset(obj + 1, 0, alloc_payload);
    }

    obj->type = desc;
    obj->elem_count = elem_count;
    obj->payload_bytes = total_bytes;
    obj->marked = 0;

    if (tc != nullptr) {
        obj->next = tc->pending_large_head;
        tc->pending_large_head = obj;
        if (tc->pending_large_tail == nullptr) {
            tc->pending_large_tail = obj;
        }
        __atomic_store_n(&tc->pending_objs, tc->pending_objs + 1, __ATOMIC_RELAXED);
        __atomic_store_n(&tc->pending_bytes, tc->pending_bytes + total_bytes, __ATOMIC_RELAXED);
    } else {
        baf_thread_detail::HeapAccess access;
        obj->next = g_large_objects;
        g_large_objects = obj;
        ++g_live_objects;
        g_bytes_allocated += total_bytes;
    }
    return obj + 1;
}

inline void* alloc_small_array_from_span(GcSpan* s, const BafTypeDesc* elem_desc, uint64_t elem_count,
                                         uint64_t total_bytes, bool zero_payload) {
    void* slot_ptr = nullptr;
    uint32_t slot = 0;
    if (s->free_list != nullptr) {
        slot_ptr = s->free_list;
        s->free_list = *reinterpret_cast<void**>(slot_ptr);
        slot = static_cast<uint32_t>((reinterpret_cast<uintptr_t>(slot_ptr) - s->data_base) >> s->slot_shift);
        if (zero_payload || s->has_ptrs) {
            zero_fast(slot_ptr, sizeof(SmallArrHdr) + total_bytes);
        }
    } else {
        slot = s->free_cursor++;
        slot_ptr = reinterpret_cast<void*>(s->data_base + (static_cast<uintptr_t>(slot) << s->slot_shift));
        if (zero_payload && !s->has_ptrs) {
            zero_fast(reinterpret_cast<uint8_t*>(slot_ptr) + sizeof(SmallArrHdr), total_bytes);
        }
    }
    set_bit(s->alloc_bits, slot);
    ++s->live_count;
    auto* ah = static_cast<SmallArrHdr*>(slot_ptr);
    ah->type = elem_desc;
    ah->elem_count = elem_count;
    return ah + 1;
}

inline uint8_t array_slot_shift(uint64_t total_bytes) {
    const uint64_t need = sizeof(SmallArrHdr) + (total_bytes > 0 ? total_bytes : 1);
    uint8_t shift = 4;
    uint64_t sz = 1ULL << shift;
    while (sz < need) {
        sz <<= 1;
        ++shift;
    }
    return shift;
}

void* alloc_array_impl(const BafTypeDesc* elem_desc, int64_t count, bool zero_payload) {
    if (count < 0) {
        panic_gc("panic: negative array allocation count ", count, true);
    }
    const uint64_t elem_count = static_cast<uint64_t>(count);
    const uint64_t elem_size = (elem_desc != nullptr) ? elem_desc->size : 0;
    const uint64_t total_bytes = elem_size * elem_count;

    if (baf_rt_threaded && total_bytes <= kMaxSmallArrayPayload) {
        ThreadGcCache* tc = baf_thread_detail::current_gc_cache();
        if (__builtin_expect(!baf_thread_detail::stop_requested() && tc->pending_bytes < tc->budget_bytes, 1)) {
            const uint8_t shift = array_slot_shift(total_bytes);
            const bool noscan = !type_has_ptrs(elem_desc) && (elem_desc == nullptr || elem_desc->finalize_fn == nullptr);
            GcSpan*& cached_span = noscan ? tc->noscan_arr_spans[shift - 3] : tc->scan_arr_spans[shift - 3];
            GcSpan* s = cached_span;
            if (s != nullptr) {
                if (span_has_free(s)) {
                    void* res = alloc_small_array_from_span(s, elem_desc, elem_count, total_bytes, zero_payload);
                    __atomic_store_n(&tc->pending_objs, tc->pending_objs + 1, __ATOMIC_RELAXED);
                    __atomic_store_n(&tc->pending_bytes, tc->pending_bytes + s->slot_size, __ATOMIC_RELAXED);
                    if (!span_has_free(s)) {
                        cached_span = nullptr;
                    }
                    return res;
                }
                cached_span = nullptr;
            }
        }
    }

    const uint64_t alloc_payload = (total_bytes > 0) ? total_bytes : 1;
    if (total_bytes > kMaxSmallArrayPayload) {
        return alloc_large_object_unlocked(elem_desc, elem_count, total_bytes, alloc_payload, zero_payload);
    }

    baf_thread_detail::HeapAccess access;
    ThreadGcCache* tc = baf_rt_threaded ? baf_thread_detail::current_gc_cache() : nullptr;
    if (tc != nullptr) {
        flush_self_pending(tc);
    }
    sync_fast_alloc();

    if (g_bytes_allocated + alloc_payload >= g_gc_threshold || external_allocation_limit_reached()) {
        collect_locked();
    }

    SpanBucket* b = get_array_bucket(elem_desc, total_bytes);
    GcSpan* s = nullptr;
    if (tc != nullptr) {
        GcSpan*& cached_span = (!b->has_ptrs && !b->has_finalizer)
                                   ? tc->noscan_arr_spans[b->slot_shift - 3]
                                   : tc->scan_arr_spans[b->slot_shift - 3];
        if (cached_span != nullptr && span_has_free(cached_span)) {
            s = cached_span;
        } else {
            cached_span = nullptr;
        }
    }
    if (s == nullptr) {
        s = b->partial_head;
        if (s == nullptr) {
            s = create_span_for_bucket(b);
        }
    }
    void* res = alloc_small_array_from_span(s, elem_desc, elem_count, total_bytes, zero_payload);
    ++g_live_objects;
    g_bytes_allocated += s->slot_size;

    if (tc != nullptr) {
        unlink_partial_span(s);
        GcSpan*& cached_span = (!b->has_ptrs && !b->has_finalizer)
                                   ? tc->noscan_arr_spans[b->slot_shift - 3]
                                   : tc->scan_arr_spans[b->slot_shift - 3];
        if (cached_span != nullptr && cached_span != s) {
            return_span_to_bucket(cached_span);
            cached_span = nullptr;
        }
        if (span_has_free(s)) {
            cached_span = s;
        }
        tc->budget_bytes = compute_thread_budget();
    } else if (!span_has_free(s)) {
        unlink_partial_span(s);
    }
    return res;
}

void cache_thread_obj_span(ThreadGcCache* tc, const BafTypeDesc* desc, GcSpan* s) {
    if (tc == nullptr || desc == nullptr || !span_has_free(s)) {
        return;
    }
    int64_t empty_idx = -1;
    for (uint64_t i = 0; i < kThreadObjCacheSlots; ++i) {
        if (tc->obj_descs[i] == desc) {
            if (tc->obj_spans[i] != nullptr && tc->obj_spans[i] != s) {
                return_span_to_bucket(tc->obj_spans[i]);
            }
            tc->obj_spans[i] = s;
            return;
        }
        if (tc->obj_descs[i] == nullptr && empty_idx < 0) {
            empty_idx = static_cast<int64_t>(i);
        }
    }
    uint64_t idx = (empty_idx >= 0) ? static_cast<uint64_t>(empty_idx)
                                    : (tc->obj_next_evict++ % kThreadObjCacheSlots);
    if (tc->obj_spans[idx] != nullptr) {
        return_span_to_bucket(tc->obj_spans[idx]);
    }
    tc->obj_descs[idx] = desc;
    tc->obj_spans[idx] = s;
}

} // namespace

namespace baf_gc_detail {

void resize_external_allocation(uint64_t old_bytes, uint64_t new_bytes) {
    // The replacement table is a fresh allocation even when its capacity is unchanged.
    if (new_bytes > 0) {
        __atomic_fetch_add(&g_external_total_allocs, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&g_external_total_bytes, new_bytes, __ATOMIC_RELAXED);
    }
    if (new_bytes > old_bytes) {
        __atomic_fetch_add(&g_external_bytes, new_bytes - old_bytes, __ATOMIC_RELAXED);
    } else if (old_bytes > new_bytes) {
        __atomic_fetch_sub(&g_external_bytes, old_bytes - new_bytes, __ATOMIC_RELAXED);
    }
}

void poll_external_allocation_pressure() {
    if (!external_allocation_limit_reached()) {
        return;
    }
    baf_thread_detail::HeapAccess access;
    if (external_allocation_limit_reached()) {
        collect_locked();
    }
}

} // namespace baf_gc_detail

extern "C" {

BafGcFastAlloc baf_gc_fast = {nullptr, nullptr, nullptr};
BafGcFrame* baf_gc_top = nullptr;

void baf_rt_init(void) {
    baf_gc_top = nullptr;
    g_gc_threshold = kMinThresholdBytes;
    g_fast_span = nullptr;
    baf_gc_fast = {nullptr, nullptr, nullptr};
}

void baf_rt_shutdown(void) {
    sync_fast_alloc();
    baf_thread_detail::for_each_thread_gc_cache(flush_thread_cache);
    shutdown_task_resources();

    shutdown_spans();

    LargeObj* obj = g_large_objects;
    while (obj != nullptr) {
        LargeObj* next = obj->next;
        if (obj->type != nullptr && obj->type->finalize_fn != nullptr) {
            obj->type->finalize_fn(obj + 1);
        }
        baf_sys_munmap(obj, obj->mmap_bytes);
        obj = next;
    }
    g_large_objects = nullptr;

    for (uint64_t p = 0; p <= kMaxLargeCachePages; ++p) {
        LargeObj* cached = g_large_cache_bins[p];
        while (cached != nullptr) {
            LargeObj* next = cached->next;
            baf_sys_munmap(cached, cached->mmap_bytes);
            cached = next;
        }
        g_large_cache_bins[p] = nullptr;
    }
    g_large_cache_bytes = 0;
    g_thread_large_cache_bytes = 0;

    shutdown_span_tables();
    shutdown_mark_stack();

    g_live_objects = 0;
    g_bytes_allocated = 0;
    g_reclaimed_objects = 0;
    g_reclaimed_bytes = 0;
    g_collections = 0;
    g_last_pause_ns = 0;
    g_gc_threshold = kMinThresholdBytes;
    __atomic_store_n(&g_external_bytes, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_external_threshold, kMinExternalThresholdBytes, __ATOMIC_RELAXED);
    __atomic_store_n(&g_external_total_allocs, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_external_total_bytes, 0, __ATOMIC_RELAXED);
    baf_gc_top = nullptr;
}

void* baf_gc_alloc_slow(const BafTypeDesc* desc) {
    const uint64_t total_bytes = (desc != nullptr) ? desc->size : 0;
    const uint64_t alloc_payload = (total_bytes > 0) ? total_bytes : 1;
    if (total_bytes > kMaxSmallSingleBytes) {
        return alloc_large_object_unlocked(desc, 1, total_bytes, alloc_payload, true);
    }

    baf_thread_detail::HeapAccess access;
    ThreadGcCache* tc = baf_rt_threaded ? baf_thread_detail::current_gc_cache() : nullptr;
    if (tc != nullptr) {
        flush_self_pending(tc);
    }
    sync_fast_alloc();

    if (g_bytes_allocated + alloc_payload >= g_gc_threshold || external_allocation_limit_reached()) {
        collect_locked();
    }

    GcSpan* s = nullptr;
    if (tc != nullptr && desc != nullptr) {
        for (uint64_t i = 0; i < kThreadObjCacheSlots; ++i) {
            if (tc->obj_descs[i] == desc) {
                if (tc->obj_spans[i] != nullptr && span_has_free(tc->obj_spans[i])) {
                    s = tc->obj_spans[i];
                } else {
                    tc->obj_descs[i] = nullptr;
                    tc->obj_spans[i] = nullptr;
                }
                break;
            }
        }
    }

    if (s == nullptr) {
        SpanBucket* b = get_type_bucket(desc);
        s = b->partial_head;
        if (s == nullptr) {
            s = create_span_for_bucket(b);
        }
    }

    void* ptr = nullptr;
    if (s->free_list != nullptr) {
        ptr = s->free_list;
        s->free_list = *reinterpret_cast<void**>(ptr);
        const uint32_t slot = static_cast<uint32_t>((reinterpret_cast<uintptr_t>(ptr) - s->data_base) >> s->slot_shift);
        set_bit(s->alloc_bits, slot);
        ++s->live_count;
        zero_fast(ptr, total_bytes);
    } else {
        const uint16_t slot = s->free_cursor++;
        ptr = reinterpret_cast<void*>(s->data_base + (static_cast<uintptr_t>(slot) << s->slot_shift));
        set_bit(s->alloc_bits, slot);
        ++s->live_count;
    }
    ++g_live_objects;
    g_bytes_allocated += total_bytes;

    if (tc != nullptr) {
        unlink_partial_span(s);
        if (span_has_free(s)) {
            cache_thread_obj_span(tc, desc, s);
        } else if (desc != nullptr) {
            for (uint64_t i = 0; i < kThreadObjCacheSlots; ++i) {
                if (tc->obj_spans[i] == s) {
                    tc->obj_descs[i] = nullptr;
                    tc->obj_spans[i] = nullptr;
                    break;
                }
            }
        }
        tc->budget_bytes = compute_thread_budget();
    } else if (!span_has_free(s)) {
        unlink_partial_span(s);
    } else if (desc != nullptr && g_bytes_allocated + alloc_payload < g_gc_threshold) {
        const uint64_t span_rem = static_cast<uint64_t>(s->capacity - s->free_cursor);
        const uint64_t budget_rem = (g_gc_threshold - g_bytes_allocated - 1) / alloc_payload;
        const uint64_t arm_slots = (span_rem < budget_rem) ? span_rem : budget_rem;
        if (arm_slots > 0) {
            g_fast_span = s;
            g_fast_start_cursor = s->free_cursor;
            g_fast_slot_shift = s->slot_shift;
            g_fast_payload_bytes = s->payload_bytes;
            baf_gc_fast.desc = desc;
            baf_gc_fast.cur = reinterpret_cast<uint8_t*>(
                s->data_base + (static_cast<uintptr_t>(s->free_cursor) << s->slot_shift));
            baf_gc_fast.end = baf_gc_fast.cur + (arm_slots << s->slot_shift);
        }
    }

    return ptr;
}

void* baf_gc_alloc_array(const BafTypeDesc* elem_desc, int64_t count) {
    return alloc_array_impl(elem_desc, count, true);
}

void* baf_gc_alloc_array_uninit(const BafTypeDesc* elem_desc, int64_t count) {
    return alloc_array_impl(elem_desc, count, type_has_ptrs(elem_desc));
}

void baf_gc_collect(void) {
    baf_thread_detail::HeapAccess access;
    collect_locked();
}

int64_t baf_gc_live_objects(void) {
    baf_thread_detail::HeapAccess access;
    sync_fast_alloc();
    uint64_t extra_objs = 0;
    uint64_t extra_bytes = 0;
    baf_thread_detail::sum_thread_gc_pending(&extra_objs, &extra_bytes);
    return static_cast<int64_t>(g_live_objects + extra_objs);
}

int64_t baf_gc_bytes_allocated(void) {
    baf_thread_detail::HeapAccess access;
    sync_fast_alloc();
    uint64_t extra_objs = 0;
    uint64_t extra_bytes = 0;
    baf_thread_detail::sum_thread_gc_pending(&extra_objs, &extra_bytes);
    return static_cast<int64_t>(g_bytes_allocated + extra_bytes);
}

void baf_gc_allocation_totals(uint64_t* allocs_out, uint64_t* bytes_out) {
    baf_thread_detail::HeapAccess access;
    baf_thread_detail::stop_world();
    uint64_t pending_objects = 0;
    uint64_t pending_bytes = 0;
    baf_thread_detail::sum_thread_gc_pending(&pending_objects, &pending_bytes);
    if (g_fast_span != nullptr) {
        const uint64_t fast_objects = fast_alloc_cursor(g_fast_span) - g_fast_start_cursor;
        pending_objects += fast_objects;
        pending_bytes += fast_objects * g_fast_payload_bytes;
    }
    *allocs_out = g_live_objects + g_reclaimed_objects + pending_objects +
                  __atomic_load_n(&g_external_total_allocs, __ATOMIC_RELAXED);
    *bytes_out = g_bytes_allocated + g_reclaimed_bytes + pending_bytes +
                 __atomic_load_n(&g_external_total_bytes, __ATOMIC_RELAXED);
    baf_thread_detail::resume_world();
}

int64_t baf_gc_collections(void) {
    baf_thread_detail::HeapAccess access;
    return static_cast<int64_t>(g_collections);
}

int64_t baf_gc_last_pause_ns(int64_t* collections_out) {
    baf_thread_detail::HeapAccess access;
    if (collections_out != nullptr) {
        *collections_out = static_cast<int64_t>(g_collections);
    }
    return g_last_pause_ns;
}

void baf_gc_set_threshold(int64_t bytes) {
    baf_thread_detail::HeapAccess access;
    if (baf_rt_threaded) {
        baf_thread_detail::stop_world();
        sync_fast_alloc();
        baf_thread_detail::for_each_thread_gc_cache(flush_thread_cache);
        g_gc_threshold = (bytes > 0) ? static_cast<uint64_t>(bytes) : 1;
        baf_thread_detail::resume_world();
        return;
    }
    sync_fast_alloc();
    g_gc_threshold = (bytes > 0) ? static_cast<uint64_t>(bytes) : 1;
}

} // extern "C"
