#include "gc_collect_internal.hpp"
#include "thread_internal.hpp"

namespace baf_gc_detail {

LargeRange* g_large_index = nullptr;
uint64_t g_large_index_len = 0;
uintptr_t g_large_min = 0;
uintptr_t g_large_max = 0;

namespace {

constexpr uint64_t kMarkStackInitCap = 4096;

MarkItem* g_mark_stack = nullptr;
uint64_t g_mark_cap = 0;
uint64_t g_mark_top = 0;
uint64_t g_large_index_cap = 0;

void large_sift_down(LargeRange* arr, uint64_t n, uint64_t idx) {
    for (;;) {
        const uint64_t left = idx * 2 + 1;
        const uint64_t right = left + 1;
        uint64_t largest = idx;
        if (left < n && arr[left].start > arr[largest].start) {
            largest = left;
        }
        if (right < n && arr[right].start > arr[largest].start) {
            largest = right;
        }
        if (largest == idx) {
            break;
        }
        const LargeRange tmp = arr[idx];
        arr[idx] = arr[largest];
        arr[largest] = tmp;
        idx = largest;
    }
}

inline void push_mark_item(void* owner, uint32_t slot, uint32_t is_large) {
    if (g_mark_top == g_mark_cap) {
        const uint64_t new_cap = (g_mark_cap == 0) ? kMarkStackInitCap : (g_mark_cap * 2);
        auto* new_stack = static_cast<MarkItem*>(baf_sys_mmap(align_up_page(new_cap * sizeof(MarkItem))));
        if (new_stack == nullptr) {
            panic_gc("panic: out of memory growing GC mark stack", 0, false);
        }
        if (g_mark_stack != nullptr) {
            baf_rt_memcpy(new_stack, g_mark_stack, g_mark_top * sizeof(MarkItem));
            baf_sys_munmap(g_mark_stack, align_up_page(g_mark_cap * sizeof(MarkItem)));
        }
        g_mark_stack = new_stack;
        g_mark_cap = new_cap;
    }
    g_mark_stack[g_mark_top++] = MarkItem{owner, slot, is_large};
}

void mark_cb(void* ptr, void* raw_ctx) {
    auto* ctx = static_cast<MarkCtx*>(raw_ctx);
    mark_ptr_impl<false>(ptr, ctx->last_span, ctx->last_base, [](MarkItem item) {
        push_mark_item(item.owner, item.slot, item.is_large);
    });
}

void mark_from_roots_serial() {
    g_mark_top = 0;
    build_large_index();
    MarkCtx ctx{nullptr, 0, nullptr, nullptr};
    auto push_serial = [](MarkItem item) {
        push_mark_item(item.owner, item.slot, item.is_large);
    };

    for (BafGcFrame* frame = baf_gc_top; frame != nullptr; frame = frame->prev) {
        for (uint64_t i = 0; i < frame->root_count; ++i) {
            mark_ptr_impl<false>(frame->roots[i], ctx.last_span, ctx.last_base, push_serial);
        }
    }
    mark_task_roots(mark_cb, &ctx);

    while (g_mark_top > 0) {
        const MarkItem item = g_mark_stack[--g_mark_top];
        if (item.is_large != 0) {
            auto* obj = static_cast<LargeObj*>(item.owner);
            trace_object_impl<false>(obj->type, reinterpret_cast<uint8_t*>(obj + 1),
                                     obj->elem_count, ctx, mark_cb, push_serial);
            continue;
        }

        auto* span = static_cast<GcSpan*>(item.owner);
        const uintptr_t slot_addr = span->data_base + (static_cast<uintptr_t>(item.slot) << span->slot_shift);
        if (!span->is_array_span) {
            if (span->single_ptr_offset >= 0) {
                void* child = *reinterpret_cast<void* const*>(
                    slot_addr + static_cast<uintptr_t>(span->single_ptr_offset));
                mark_ptr_impl<false>(child, ctx.last_span, ctx.last_base, push_serial);
            } else if (span->has_pointer_pair) {
                void* const* p = reinterpret_cast<void* const*>(slot_addr);
                mark_ptr_impl<false>(p[0], ctx.last_span, ctx.last_base, push_serial);
                mark_ptr_impl<false>(p[1], ctx.last_span, ctx.last_base, push_serial);
            } else {
                trace_object_impl<false>(span->type, reinterpret_cast<uint8_t*>(slot_addr),
                                         1, ctx, mark_cb, push_serial);
            }
        } else {
            auto* ah = reinterpret_cast<SmallArrHdr*>(slot_addr);
            trace_object_impl<false>(ah->type, reinterpret_cast<uint8_t*>(ah + 1),
                                     ah->elem_count, ctx, mark_cb, push_serial);
        }
    }
}

uint64_t sweep_serial() {
    GcSpan* span = g_all_spans;
    while (span != nullptr) {
        GcSpan* next_span = span->all_next;
        if (span->has_finalizer) {
            sweep_span_with_finalizer(span);
            span = next_span;
            continue;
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
                span = next_span;
                continue;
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
        } else if (freed > 0 && !span->in_partial) {
            link_partial_span(span);
        }

        span = next_span;
    }

    return sweep_large_objects();
}

} // namespace

void build_large_index() {
    uint64_t count = 0;
    for (LargeObj* obj = g_large_objects; obj != nullptr; obj = obj->next) {
        ++count;
    }
    g_large_index_len = count;
    if (count == 0) {
        g_large_min = 0;
        g_large_max = 0;
        return;
    }
    if (count > g_large_index_cap) {
        uint64_t new_cap = (g_large_index_cap == 0) ? 256 : g_large_index_cap;
        while (new_cap < count) {
            new_cap *= 2;
        }
        auto* next_idx = static_cast<LargeRange*>(baf_sys_mmap(align_up_page(new_cap * sizeof(LargeRange))));
        if (next_idx == nullptr) {
            panic_gc("panic: out of memory building GC large object index", 0, false);
        }
        if (g_large_index != nullptr) {
            baf_sys_munmap(g_large_index, align_up_page(g_large_index_cap * sizeof(LargeRange)));
        }
        g_large_index = next_idx;
        g_large_index_cap = new_cap;
    }

    uint64_t i = 0;
    uintptr_t max_end = 0;
    for (LargeObj* obj = g_large_objects; obj != nullptr; obj = obj->next) {
        const uintptr_t start = reinterpret_cast<uintptr_t>(obj + 1);
        const uint64_t span_bytes = (obj->payload_bytes > 0) ? obj->payload_bytes : 1;
        const uintptr_t end = start + static_cast<uintptr_t>(span_bytes);
        g_large_index[i++] = LargeRange{start, end, obj};
        if (end > max_end) {
            max_end = end;
        }
    }

    for (uint64_t k = count / 2; k > 0; --k) {
        large_sift_down(g_large_index, count, k - 1);
    }
    for (uint64_t end = count; end > 1; --end) {
        const LargeRange tmp = g_large_index[0];
        g_large_index[0] = g_large_index[end - 1];
        g_large_index[end - 1] = tmp;
        large_sift_down(g_large_index, end - 1, 0);
    }
    g_large_min = g_large_index[0].start;
    g_large_max = max_end;
}

void sweep_span_with_finalizer(GcSpan* span) {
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
    } else if (freed > 0 && !span->in_partial) {
        link_partial_span(span);
    }
}

uint64_t sweep_large_objects() {
    uint64_t live_large_bytes = 0;
    LargeObj** cur = &g_large_objects;
    while (*cur != nullptr) {
        LargeObj* obj = *cur;
        if (obj->marked != 0) {
            obj->marked = 0;
            live_large_bytes += obj->mmap_bytes;
            cur = &obj->next;
        } else {
            *cur = obj->next;
            void* payload = obj + 1;
            if (obj->type != nullptr && obj->type->finalize_fn != nullptr) {
                obj->type->finalize_fn(payload);
            }
            const uint64_t obj_size = obj->payload_bytes;
            g_bytes_allocated = (g_bytes_allocated >= obj_size) ? (g_bytes_allocated - obj_size) : 0;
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
                baf_sys_munmap(obj, obj->mmap_bytes);
            }
        }
    }
    return live_large_bytes;
}

uint64_t collect_heap() {
    if (baf_thread_detail::gc_worker_count() > 1 &&
        baf_thread_detail::hooks.collect_heap_parallel != nullptr) {
        return baf_thread_detail::hooks.collect_heap_parallel();
    }
    mark_from_roots_serial();
    const uint64_t live_large_bytes = sweep_serial();
    shrink_span_table();
    return live_large_bytes;
}

void shutdown_mark_stack() {
    if (g_mark_stack != nullptr) {
        baf_sys_munmap(g_mark_stack, align_up_page(g_mark_cap * sizeof(MarkItem)));
        g_mark_stack = nullptr;
    }
    g_mark_cap = 0;
    g_mark_top = 0;
    if (g_large_index != nullptr) {
        baf_sys_munmap(g_large_index, align_up_page(g_large_index_cap * sizeof(LargeRange)));
        g_large_index = nullptr;
    }
    g_large_index_cap = 0;
    g_large_index_len = 0;
    g_large_min = 0;
    g_large_max = 0;
}

} // namespace baf_gc_detail
