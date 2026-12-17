#include "gc_collect_internal.hpp"
#include "thread_internal.hpp"

namespace baf_gc_detail {

namespace {

constexpr uint32_t kMarkChunkCap = 128;
constexpr uint32_t kMarkLocalCap = 256;
constexpr uint64_t kArrayRangePointerSlots = 4096;
constexpr uint32_t kMaxSweepWorkers = 128;

struct MarkChunk {
    MarkChunk* next;
    uint32_t count;
    // A range chunk contains one large-object item. Ordinary chunks have a zero end.
    uint64_t range_begin;
    uint64_t range_end;
    MarkItem items[kMarkChunkCap];
};

struct MarkSlab {
    MarkSlab* next;
    uint64_t bytes;
};

struct alignas(64) SweepStats {
    uint64_t freed_objs;
    uint64_t freed_bytes;
};

baf_thread_detail::Mutex g_mark_work_mutex;
MarkChunk* g_mark_work_head = nullptr;
MarkChunk* g_mark_chunk_free = nullptr;
MarkSlab* g_mark_chunk_slabs = nullptr;
alignas(64) int32_t g_mark_working = 0;

GcSpan** g_sweep_spans = nullptr;
uint64_t g_sweep_cap = 0;
uint64_t g_sweep_len = 0;
alignas(64) uint64_t g_sweep_cursor = 0;
SweepStats g_sweep_stats[kMaxSweepWorkers] = {};

inline void cpu_pause_gc() {
#if defined(__x86_64__)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    asm volatile("yield");
#endif
}

MarkChunk* alloc_mark_chunk_locked() {
    if (g_mark_chunk_free == nullptr) {
        constexpr uint64_t kSlabBytes = 64 * 1024;
        auto* raw = static_cast<uint8_t*>(baf_sys_mmap(kSlabBytes));
        if (raw == nullptr) {
            panic_gc("panic: out of memory allocating GC mark chunks", 0, false);
        }
        auto* slab = reinterpret_cast<MarkSlab*>(raw);
        slab->next = g_mark_chunk_slabs;
        slab->bytes = kSlabBytes;
        g_mark_chunk_slabs = slab;

        const uint64_t hdr = (sizeof(MarkSlab) + 15) & ~uint64_t(15);
        const uint64_t stride = (sizeof(MarkChunk) + 15) & ~uint64_t(15);
        for (uint64_t off = hdr; off + stride <= kSlabBytes; off += stride) {
            auto* c = reinterpret_cast<MarkChunk*>(raw + off);
            c->next = g_mark_chunk_free;
            g_mark_chunk_free = c;
        }
    }
    MarkChunk* c = g_mark_chunk_free;
    g_mark_chunk_free = c->next;
    c->next = nullptr;
    c->count = 0;
    c->range_end = 0;
    return c;
}

void mark_cb_parallel(void* ptr, void* raw_ctx) {
    auto* ctx = static_cast<MarkCtx*>(raw_ctx);
    mark_ptr_impl<true>(ptr, ctx->last_span, ctx->last_base, [&](MarkItem item) {
        ctx->push_fn(ctx->push_ctx, item);
    });
}

void push_root_seed(void* raw_cur_ptr, MarkItem item) {
    auto** cur_ptr = static_cast<MarkChunk**>(raw_cur_ptr);
    if (item.is_large != 0) {
        MarkChunk* single = alloc_mark_chunk_locked();
        single->items[0] = item;
        single->count = 1;
        single->next = g_mark_work_head;
        g_mark_work_head = single;
        return;
    }
    MarkChunk* cur = *cur_ptr;
    if (cur == nullptr) {
        cur = alloc_mark_chunk_locked();
        *cur_ptr = cur;
    }
    cur->items[cur->count++] = item;
    if (cur->count >= 16) {
        cur->next = g_mark_work_head;
        g_mark_work_head = cur;
        *cur_ptr = nullptr;
    }
}

void parallel_mark_worker(uint32_t, void*) {
    MarkItem local[kMarkLocalCap];
    uint32_t local_top = 0;
    MarkChunk* spare = nullptr;
    bool marked = false;
    uint64_t range_begin = 0;
    uint64_t range_end = 0;

    struct PushCtx {
        MarkItem* local;
        uint32_t* local_top;
        MarkChunk** spare;
    } pctx{local, &local_top, &spare};

    auto push_local = [&](MarkItem item) {
        if (local_top == kMarkLocalCap) {
            if (spare == nullptr) {
                baf_thread_detail::Lock lock(g_mark_work_mutex);
                spare = alloc_mark_chunk_locked();
            }
            spare->count = kMarkChunkCap;
            spare->range_end = 0;
            for (uint32_t i = 0; i < kMarkChunkCap; ++i) {
                spare->items[i] = local[i];
                local[i] = local[i + kMarkChunkCap];
            }
            local_top = kMarkChunkCap;
            {
                baf_thread_detail::Lock lock(g_mark_work_mutex);
                spare->next = g_mark_work_head;
                g_mark_work_head = spare;
                spare = nullptr;
            }
        }
        local[local_top++] = item;
    };

    auto push_cb = [](void* raw, MarkItem item) {
        auto* pc = static_cast<PushCtx*>(raw);
        if (*pc->local_top == kMarkLocalCap) {
            if (*pc->spare == nullptr) {
                baf_thread_detail::Lock lock(g_mark_work_mutex);
                *pc->spare = alloc_mark_chunk_locked();
            }
            MarkChunk* sp = *pc->spare;
            sp->count = kMarkChunkCap;
            sp->range_end = 0;
            for (uint32_t i = 0; i < kMarkChunkCap; ++i) {
                sp->items[i] = pc->local[i];
                pc->local[i] = pc->local[i + kMarkChunkCap];
            }
            *pc->local_top = kMarkChunkCap;
            {
                baf_thread_detail::Lock lock(g_mark_work_mutex);
                sp->next = g_mark_work_head;
                g_mark_work_head = sp;
                *pc->spare = nullptr;
            }
        }
        pc->local[(*pc->local_top)++] = item;
    };

    MarkCtx ctx{nullptr, 0, push_cb, &pctx};

    for (;;) {
        if (local_top == 0) {
            bool done = false;
            {
                baf_thread_detail::Lock lock(g_mark_work_mutex);
                if (g_mark_work_head != nullptr) {
                    marked = true;
                    MarkChunk* chunk = g_mark_work_head;
                    g_mark_work_head = chunk->next;
                    __atomic_add_fetch(&g_mark_working, 1, __ATOMIC_SEQ_CST);
                    const uint32_t cnt = chunk->count;
                    range_end = chunk->range_end;
                    if (range_end != 0) {
                        range_begin = chunk->range_begin;
                    }
                    for (uint32_t i = 0; i < cnt; ++i) {
                        local[i] = chunk->items[i];
                    }
                    local_top = cnt;
                    if (spare == nullptr) {
                        spare = chunk;
                    } else {
                        chunk->next = g_mark_chunk_free;
                        g_mark_chunk_free = chunk;
                    }
                } else if (__atomic_load_n(&g_mark_working, __ATOMIC_SEQ_CST) == 0) {
                    done = true;
                }
            }
            if (done) {
                break;
            }
            if (local_top == 0) {
                for (int s = 0; s < 16; ++s) {
                    cpu_pause_gc();
                }
                continue;
            }
        }

        while (local_top > 0) {
            const MarkItem item = local[--local_top];
            if (item.is_large != 0) {
                auto* obj = static_cast<LargeObj*>(item.owner);
                auto* payload = reinterpret_cast<uint8_t*>(obj + 1);
                const BafTypeDesc* desc = obj->type;
                const uint64_t first = range_end != 0 ? range_begin : 0;
                uint64_t end = range_end != 0 ? range_end : obj->elem_count;
                range_end = 0;
                if (desc->trace_fn == nullptr) {
                    const uint64_t max_elements = desc->ptr_count < kArrayRangePointerSlots
                                                       ? kArrayRangePointerSlots / desc->ptr_count : 1;
                    while (end - first > max_elements) {
                        const uint64_t mid = first + (end - first) / 2;
                        baf_thread_detail::Lock lock(g_mark_work_mutex);
                        MarkChunk* range = spare != nullptr ? spare : alloc_mark_chunk_locked();
                        spare = nullptr;
                        range->items[0] = item;
                        range->range_begin = mid;
                        range->range_end = end;
                        range->count = 1;
                        range->next = g_mark_work_head;
                        g_mark_work_head = range;
                        end = mid;
                    }
                    payload += first * desc->size;
                }
                trace_object_impl<true>(desc, payload, end - first,
                                        ctx, mark_cb_parallel, push_local);
                continue;
            }

            auto* span = static_cast<GcSpan*>(item.owner);
            const uintptr_t slot_addr = span->data_base + (static_cast<uintptr_t>(item.slot) << span->slot_shift);
            if (!span->is_array_span) {
                if (span->single_ptr_offset >= 0) {
                    void* child = *reinterpret_cast<void* const*>(
                        slot_addr + static_cast<uintptr_t>(span->single_ptr_offset));
                    mark_ptr_impl<true>(child, ctx.last_span, ctx.last_base, push_local);
                } else if (span->has_pointer_pair) {
                    void* const* p = reinterpret_cast<void* const*>(slot_addr);
                    mark_ptr_impl<true>(p[0], ctx.last_span, ctx.last_base, push_local);
                    mark_ptr_impl<true>(p[1], ctx.last_span, ctx.last_base, push_local);
                } else {
                    trace_object_impl<true>(span->type, reinterpret_cast<uint8_t*>(slot_addr),
                                            1, ctx, mark_cb_parallel, push_local);
                }
            } else {
                auto* ah = reinterpret_cast<SmallArrHdr*>(slot_addr);
                trace_object_impl<true>(ah->type, reinterpret_cast<uint8_t*>(ah + 1),
                                        ah->elem_count, ctx, mark_cb_parallel, push_local);
            }
        }
        __atomic_sub_fetch(&g_mark_working, 1, __ATOMIC_SEQ_CST);
    }

    if (marked) {
        __atomic_fetch_add(&g_last_cycle.mark_workers, 1, __ATOMIC_RELAXED);
    }
    if (spare != nullptr) {
        baf_thread_detail::Lock lock(g_mark_work_mutex);
        spare->next = g_mark_chunk_free;
        g_mark_chunk_free = spare;
    }
}

void mark_from_roots_parallel() {
    prepare_large_index_for_mark();
    const int64_t roots_started = baf_time_monotonic_ns();
    g_mark_work_head = nullptr;
    __atomic_store_n(&g_mark_working, 0, __ATOMIC_RELAXED);

    MarkChunk* seed_cur = nullptr;
    MarkCtx root_ctx{nullptr, 0, push_root_seed, &seed_cur};
    for (BafGcFrame* frame = baf_gc_top; frame != nullptr; frame = frame->prev) {
        for (uint64_t i = 0; i < frame->root_count; ++i) {
            mark_cb_parallel(frame->roots[i], &root_ctx);
        }
    }
    mark_task_roots(mark_cb_parallel, &root_ctx);
    if (seed_cur != nullptr) {
        if (seed_cur->count > 0) {
            seed_cur->next = g_mark_work_head;
            g_mark_work_head = seed_cur;
        } else {
            seed_cur->next = g_mark_chunk_free;
            g_mark_chunk_free = seed_cur;
        }
    }

    const int64_t mark_started = baf_time_monotonic_ns();
    g_last_cycle.roots_ns = mark_started - roots_started;
    if (g_mark_work_head != nullptr) {
        baf_thread_detail::run_gc_parallel(parallel_mark_worker, nullptr, g_recruit_idle_markers);
    }
    g_last_cycle.mark_ns = baf_time_monotonic_ns() - mark_started;
}

void parallel_sweep_worker(uint32_t worker_id, void*) {
    uint64_t local_freed_objs = 0;
    uint64_t local_freed_bytes = 0;
    for (;;) {
        const uint64_t start = __atomic_fetch_add(&g_sweep_cursor, 16, __ATOMIC_RELAXED);
        if (start >= g_sweep_len) {
            break;
        }
        uint64_t end = start + 16;
        if (end > g_sweep_len) {
            end = g_sweep_len;
        }
        for (uint64_t i = start; i < end; ++i) {
            GcSpan* span = g_sweep_spans[i];
            if (span->has_finalizer) {
                span->sweep_state = 3;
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
                    local_freed_objs += live;
                    local_freed_bytes += live * per_obj;
                    span->sweep_state = 1;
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

            span->live_count = (span->live_count >= freed)
                                   ? static_cast<uint16_t>(span->live_count - freed)
                                   : 0;
            local_freed_objs += freed;
            local_freed_bytes += static_cast<uint64_t>(freed) * per_obj;
            if (span->live_count == 0) {
                span->sweep_state = 1;
            } else if (freed > 0 && !span->in_partial) {
                span->sweep_state = 2;
            } else {
                span->sweep_state = 0;
            }
        }
    }
    if (worker_id < kMaxSweepWorkers) {
        g_sweep_stats[worker_id].freed_objs += local_freed_objs;
        g_sweep_stats[worker_id].freed_bytes += local_freed_bytes;
    }
}

void sweep_parallel_spans() {
    const uint32_t nworkers = baf_thread_detail::gc_worker_count();
    uint64_t count = 0;
    for (GcSpan* span = g_all_spans; span != nullptr; span = span->all_next) {
        ++count;
    }
    if (count > 0) {
        if (count > g_sweep_cap) {
            uint64_t new_cap = (g_sweep_cap == 0) ? 256 : g_sweep_cap;
            while (new_cap < count) {
                new_cap *= 2;
            }
            auto* next_buf = static_cast<GcSpan**>(baf_sys_mmap(align_up_page(new_cap * sizeof(GcSpan*))));
            if (next_buf == nullptr) {
                panic_gc("panic: out of memory building GC sweep table", 0, false);
            }
            if (g_sweep_spans != nullptr) {
                baf_sys_munmap(g_sweep_spans, align_up_page(g_sweep_cap * sizeof(GcSpan*)));
            }
            g_sweep_spans = next_buf;
            g_sweep_cap = new_cap;
        }
        uint64_t idx = 0;
        for (GcSpan* span = g_all_spans; span != nullptr; span = span->all_next) {
            g_sweep_spans[idx++] = span;
        }
        g_sweep_len = count;
        __atomic_store_n(&g_sweep_cursor, 0, __ATOMIC_RELAXED);
        const uint32_t stat_cnt = (nworkers < kMaxSweepWorkers) ? nworkers : kMaxSweepWorkers;
        for (uint32_t i = 0; i < stat_cnt; ++i) {
            g_sweep_stats[i].freed_objs = 0;
            g_sweep_stats[i].freed_bytes = 0;
        }

        baf_thread_detail::run_gc_parallel(parallel_sweep_worker, nullptr, g_recruit_idle_markers);

        uint64_t total_freed_objs = 0;
        uint64_t total_freed_bytes = 0;
        for (uint32_t i = 0; i < stat_cnt; ++i) {
            total_freed_objs += g_sweep_stats[i].freed_objs;
            total_freed_bytes += g_sweep_stats[i].freed_bytes;
        }
        g_live_objects = (g_live_objects >= total_freed_objs) ? (g_live_objects - total_freed_objs) : 0;
        g_bytes_allocated = (g_bytes_allocated >= total_freed_bytes) ? (g_bytes_allocated - total_freed_bytes) : 0;

        for (uint64_t i = 0; i < count; ++i) {
            GcSpan* span = g_sweep_spans[i];
            if (span->sweep_state == 1) {
                release_span(span);
            } else if (span->sweep_state == 2) {
                link_partial_span(span);
            } else if (span->sweep_state == 3) {
                sweep_span_with_finalizer(span);
            }
        }
    }

}

} // namespace

void collect_heap_parallel(bool lazy_sweep) {
    mark_from_roots_parallel();
    const int64_t sweep_started = baf_time_monotonic_ns();
    if (lazy_sweep) {
        start_lazy_sweep();
    } else {
        sweep_parallel_spans();
        shrink_span_table();
        sweep_large_objects();
    }
    g_last_cycle.sweep_ns = baf_time_monotonic_ns() - sweep_started;
}

void shutdown_parallel_gc() {
    while (g_mark_chunk_slabs != nullptr) {
        MarkSlab* next = g_mark_chunk_slabs->next;
        baf_sys_munmap(g_mark_chunk_slabs, g_mark_chunk_slabs->bytes);
        g_mark_chunk_slabs = next;
    }
    g_mark_chunk_free = nullptr;
    g_mark_work_head = nullptr;
    g_mark_working = 0;
    if (g_sweep_spans != nullptr) {
        baf_sys_munmap(g_sweep_spans, align_up_page(g_sweep_cap * sizeof(GcSpan*)));
        g_sweep_spans = nullptr;
    }
    g_sweep_cap = 0;
    g_sweep_len = 0;
    g_sweep_cursor = 0;
}

} // namespace baf_gc_detail
