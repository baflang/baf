#include "gc_internal.hpp"
#include "thread_internal.hpp"

namespace baf_gc_detail {

uint64_t g_sweep_epoch = 0;
uint64_t g_large_count = 0;

namespace {

GcSpan* sweep_cursor = nullptr;
LargeObj* large_sweep_cursor = nullptr;
bool sweep_pending = false;

bool sweep_span_with_finalizer(GcSpan* span) {
    const uint32_t words = (static_cast<uint32_t>(span->free_cursor) + 63U) >> 6;
    uint16_t freed = 0;
    for (uint32_t w = 0; w < words; ++w) {
        uint64_t dead = span->alloc_bits[w] & ~span->mark_bits[w];
        span->alloc_bits[w] = span->mark_bits[w];
        span->mark_bits[w] = 0;
        while (dead != 0) {
            const uint32_t bit = static_cast<uint32_t>(__builtin_ctzll(dead));
            dead &= dead - 1;
            const uint32_t slot = (w << 6) + bit;
            const uintptr_t slot_addr = span->data_base + (static_cast<uintptr_t>(slot) << span->slot_shift);

            uint64_t obj_bytes = 0;
            if (!span->is_array_span) {
                span->type->finalize_fn(reinterpret_cast<void*>(slot_addr));
                obj_bytes = span->payload_bytes;
            } else {
                auto* ah = reinterpret_cast<SmallArrHdr*>(slot_addr);
                if (ah->type != nullptr && ah->type->finalize_fn != nullptr) {
                    ah->type->finalize_fn(reinterpret_cast<void*>(ah + 1));
                }
                obj_bytes = span->slot_size;
            }
            g_bytes_allocated = (g_bytes_allocated >= obj_bytes) ? (g_bytes_allocated - obj_bytes) : 0;

            *reinterpret_cast<void**>(slot_addr) = span->free_list;
            span->free_list = reinterpret_cast<void*>(slot_addr);
            ++freed;
        }
    }

    span->live_count = (span->live_count >= freed) ? static_cast<uint16_t>(span->live_count - freed) : 0;
    g_live_objects = (g_live_objects >= freed) ? (g_live_objects - freed) : 0;

    if (span->live_count == 0) {
        release_span(span);
        return false;
    }
    if (freed > 0 && !span->in_partial) {
        link_partial_span(span);
    }
    return true;
}

bool sweep_one_span(GcSpan* span) {
    if (span->birth_epoch == g_alloc_epoch) {
        return true; // Born during marking, and possibly in use by a task's cache.
    }
    if (span->has_finalizer) {
        return sweep_span_with_finalizer(span);
    }
    const uint32_t words = (static_cast<uint32_t>(span->free_cursor) + 63U) >> 6;
    const uint64_t per_obj = span->is_array_span ? static_cast<uint64_t>(span->slot_size)
                                                 : static_cast<uint64_t>(span->payload_bytes);
    if (!span->is_array_span || !span->has_ptrs) {
        uint64_t any_marked = 0;
        for (uint32_t w = 0; w < words; ++w) {
            any_marked |= span->mark_bits[w];
        }
        if (any_marked == 0) {
            const uint64_t live = span->live_count;
            const uint64_t dead_bytes = live * per_obj;
            g_live_objects = (g_live_objects >= live) ? (g_live_objects - live) : 0;
            g_bytes_allocated = (g_bytes_allocated >= dead_bytes) ? (g_bytes_allocated - dead_bytes) : 0;

            release_span(span);
            return false;
        }
    }

    uint16_t freed = 0;
    for (uint32_t w = 0; w < words; ++w) {
        uint64_t dead = span->alloc_bits[w] & ~span->mark_bits[w];
        span->alloc_bits[w] = span->mark_bits[w];
        span->mark_bits[w] = 0;
        while (dead != 0) {
            const uint32_t bit = static_cast<uint32_t>(__builtin_ctzll(dead));
            dead &= dead - 1;
            const uint32_t slot = (w << 6) + bit;
            const uintptr_t slot_addr = span->data_base + (static_cast<uintptr_t>(slot) << span->slot_shift);
            *reinterpret_cast<void**>(slot_addr) = span->free_list;
            span->free_list = reinterpret_cast<void*>(slot_addr);
            ++freed;
        }
    }
    const uint64_t dead_bytes = static_cast<uint64_t>(freed) * per_obj;
    g_bytes_allocated = (g_bytes_allocated >= dead_bytes) ? (g_bytes_allocated - dead_bytes) : 0;
    span->live_count = (span->live_count >= freed) ? static_cast<uint16_t>(span->live_count - freed) : 0;
    g_live_objects = (g_live_objects >= freed) ? (g_live_objects - freed) : 0;

    if (span->live_count == 0) {
        release_span(span);
        return false;
    }
    if (freed > 0 && !span->in_partial) {
        link_partial_span(span);
    }

    return true;
}

bool sweep_for_epoch(GcSpan* span) {
    if (span == sweep_cursor) {
        sweep_cursor = span->all_next;
    }
    if (span->sweep_epoch == g_sweep_epoch) {
        return true;
    }
    span->sweep_epoch = g_sweep_epoch;
    return sweep_one_span(span);
}

void finish_sweep_if_complete() {
    if (sweep_cursor == nullptr && large_sweep_cursor == nullptr) {
        __atomic_store_n(&sweep_pending, false, __ATOMIC_RELAXED);
    }
}

bool sweep_large_object(LargeObj* obj) {
    if (obj->marked != 0 || obj->birth_epoch == g_alloc_epoch) {
        obj->marked = 0;
        return true;
    }

    --g_large_count;
    publish_pages(obj, obj->mmap_bytes, 0);
    if (obj->type != nullptr && obj->type->finalize_fn != nullptr) {
        obj->type->finalize_fn(obj + 1);
    }
    const uint64_t bytes = obj->payload_bytes;
    g_bytes_allocated = g_bytes_allocated >= bytes ? g_bytes_allocated - bytes : 0;
    if (g_live_objects > 0) {
        --g_live_objects;
    }
    const uint64_t pages = obj->mmap_bytes >> 12;
    if (pages >= 1 && pages <= kMaxLargeCachePages &&
        g_large_cache_bytes + g_thread_large_cache_bytes + obj->mmap_bytes <= kMaxLargeCacheTotalBytes) {
        obj->next = g_large_cache_bins[pages];
        g_large_cache_bins[pages] = obj;
        g_large_cache_bytes += obj->mmap_bytes;
    } else {
        retire_mapping(obj, obj->mmap_bytes);
    }
    return false;
}

} // namespace

uint64_t active_large_count() {
    return g_large_count;
}

void start_lazy_sweep() {
    ++g_sweep_epoch;
    sweep_cursor = g_all_spans;
    large_sweep_cursor = g_large_objects;
    g_large_objects = nullptr;
    g_last_cycle.lazy_sweep_spans = active_span_count();
    g_last_cycle.lazy_sweep_large_objects = active_large_count();
    __atomic_store_n(&sweep_pending, sweep_cursor != nullptr || large_sweep_cursor != nullptr, __ATOMIC_RELAXED);
}

bool has_pending_sweep() {
    return __atomic_load_n(&sweep_pending, __ATOMIC_RELAXED);
}

void sweep_pending_objects(uint64_t limit) {
    while (large_sweep_cursor != nullptr && limit > 0) {
        LargeObj* obj = large_sweep_cursor;
        large_sweep_cursor = obj->next;
        if (sweep_large_object(obj)) {
            obj->next = g_large_objects;
            g_large_objects = obj;
        }
        --limit;
    }
    while (sweep_cursor != nullptr && limit > 0) {
        sweep_for_epoch(sweep_cursor);
        --limit;
    }
    finish_sweep_if_complete();
}

GcSpan* sweep_partial_span(SpanBucket* bucket, uint64_t limit) {
    if (!has_pending_sweep()) {
        return bucket->partial_head;
    }
    for (uint64_t i = 0; i < limit; ++i) {
        GcSpan* span = bucket->partial_head;
        if (span == nullptr) {
            break;
        }
        if (sweep_for_epoch(span)) {
            return span;
        }
    }
    return nullptr;
}

void reset_sweep() {
    sweep_cursor = nullptr;
    large_sweep_cursor = nullptr;
    g_sweep_epoch = 0;
    __atomic_store_n(&sweep_pending, false, __ATOMIC_RELAXED);
}

} // namespace baf_gc_detail
