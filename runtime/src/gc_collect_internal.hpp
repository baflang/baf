#pragma once

#include "gc_internal.hpp"

namespace baf_gc_detail __attribute__((visibility("hidden"))) {

struct MarkItem {
    void* owner;
    uint32_t slot;
    uint32_t is_large;
};

struct MarkCtx {
    GcSpan* last_span;
    uintptr_t last_base;
    void (*push_fn)(void*, MarkItem);
    void* push_ctx;
};

struct LargeRange {
    uintptr_t start;
    uintptr_t end;
    LargeObj* obj;
};

extern LargeRange* g_large_index;
extern uint64_t g_large_index_len;
extern uintptr_t g_large_min;
extern uintptr_t g_large_max;

void build_large_index();
void sweep_span_with_finalizer(GcSpan* span);
uint64_t sweep_large_objects();

uint64_t collect_heap_parallel();
void shutdown_parallel_gc();

inline bool test_bit(const uint64_t* bits, uint32_t idx) {
    return ((bits[idx >> 6] >> (idx & 63)) & 1ULL) != 0;
}

inline bool test_and_set_mark_bit_atomic(uint64_t* bits, uint32_t idx) {
    const uint64_t mask = 1ULL << (idx & 63);
    uint64_t* word = &bits[idx >> 6];
    if ((__atomic_load_n(word, __ATOMIC_RELAXED) & mask) != 0) {
        return false;
    }
    return (__atomic_fetch_or(word, mask, __ATOMIC_RELAXED) & mask) == 0;
}

template <bool Parallel, typename PushFn>
inline void mark_ptr_impl(void* ptr, GcSpan*& last_span, uintptr_t& last_base, PushFn&& push) {
    if (ptr == nullptr) {
        return;
    }
    const uintptr_t addr = reinterpret_cast<uintptr_t>(ptr);
    const uintptr_t base = addr & kSpanMask;
    GcSpan* span = (base != 0 && base == last_base) ? last_span : find_span_by_base(base);
    if (span != nullptr) {
        last_base = base;
        last_span = span;
        if (addr < span->data_base) {
            return;
        }
        const uint32_t slot = static_cast<uint32_t>((addr - span->data_base) >> span->slot_shift);
        if (slot >= span->free_cursor) {
            return;
        }
        if (!test_bit(span->alloc_bits, slot)) {
            return;
        }

        const uintptr_t slot_addr = span->data_base + (static_cast<uintptr_t>(slot) << span->slot_shift);
        if (!span->is_array_span) {
            const uint64_t span_bytes = (span->payload_bytes > 0) ? span->payload_bytes : 1;
            if (addr - slot_addr >= span_bytes) {
                return;
            }
            if constexpr (Parallel) {
                if (!test_and_set_mark_bit_atomic(span->mark_bits, slot)) {
                    return;
                }
            } else {
                if (test_bit(span->mark_bits, slot)) {
                    return;
                }
                set_bit(span->mark_bits, slot);
            }
            if (span->has_ptrs) {
                push(MarkItem{span, slot, 0});
            }
            return;
        }

        if (!span->has_ptrs) {
            const uint64_t off = addr - slot_addr;
            if (off < sizeof(SmallArrHdr) || off >= span->slot_size) {
                return;
            }
            if constexpr (Parallel) {
                (void)test_and_set_mark_bit_atomic(span->mark_bits, slot);
            } else {
                if (!test_bit(span->mark_bits, slot)) {
                    set_bit(span->mark_bits, slot);
                }
            }
            return;
        }

        const auto* ah = reinterpret_cast<const SmallArrHdr*>(slot_addr);
        const uint64_t payload = (ah->type != nullptr) ? (ah->type->size * ah->elem_count) : 0;
        const uint64_t end_off = sizeof(SmallArrHdr) + (payload > 0 ? payload : 1);
        const uint64_t off = addr - slot_addr;
        if (off < sizeof(SmallArrHdr) || off >= end_off) {
            return;
        }
        if constexpr (Parallel) {
            if (!test_and_set_mark_bit_atomic(span->mark_bits, slot)) {
                return;
            }
        } else {
            if (test_bit(span->mark_bits, slot)) {
                return;
            }
            set_bit(span->mark_bits, slot);
        }
        if (type_has_ptrs(ah->type) && ah->elem_count > 0) {
            push(MarkItem{span, slot, 0});
        }
        return;
    }

    if (g_large_index_len == 0 || addr < g_large_min || addr >= g_large_max) {
        return;
    }
    uint64_t lo = 0;
    uint64_t hi = g_large_index_len;
    while (lo < hi) {
        const uint64_t mid = lo + (hi - lo) / 2;
        if (g_large_index[mid].start <= addr) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    if (lo == 0) {
        return;
    }
    const LargeRange& entry = g_large_index[lo - 1];
    if (addr < entry.end) {
        LargeObj* obj = entry.obj;
        bool claimed = false;
        if constexpr (Parallel) {
            claimed = (__atomic_load_n(&obj->marked, __ATOMIC_RELAXED) == 0) &&
                      (__atomic_exchange_n(&obj->marked, 1ULL, __ATOMIC_RELAXED) == 0);
        } else {
            if (obj->marked == 0) {
                obj->marked = 1;
                claimed = true;
            }
        }
        if (claimed) {
            if (type_has_ptrs(obj->type) && (obj->elem_count > 0 || obj->type->trace_fn != nullptr)) {
                push(MarkItem{obj, 0, 1});
            }
        }
    }
}

template <bool Parallel, typename PushFn>
inline void trace_object_impl(const BafTypeDesc* desc, uint8_t* payload, uint64_t elem_count,
                              MarkCtx& ctx, BafGcMarkCb trace_cb, PushFn&& push) {
    if (desc == nullptr) {
        return;
    }
    if (desc->trace_fn != nullptr) {
        desc->trace_fn(payload, trace_cb, &ctx);
        return;
    }
    if (desc->ptr_count == 0 || desc->ptr_offsets == nullptr) {
        return;
    }
    const uint64_t stride = desc->size;
    const uint64_t ptr_cnt = desc->ptr_count;
    const uint64_t* offsets = desc->ptr_offsets;
    for (uint64_t e = 0; e < elem_count; ++e) {
        uint8_t* elem_base = payload + e * stride;
        for (uint64_t i = 0; i < ptr_cnt; ++i) {
            void* child = *reinterpret_cast<void* const*>(elem_base + offsets[i]);
            mark_ptr_impl<Parallel>(child, ctx.last_span, ctx.last_base, push);
        }
    }
}

} // namespace baf_gc_detail
