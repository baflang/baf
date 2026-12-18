#include "gc_internal.hpp"
#include "sys_internal.hpp"
#include "thread_internal.hpp"

#include <cstdint>
#include <sys/syscall.h>
#include <time.h>

extern "C" {

BafGcFrame** baf_gc_top_slot(void) {
    if (!baf_rt_threaded) {
        return &baf_gc_top;
    }
    auto* w = baf_thread_detail::current_worker_header();
    if (w == nullptr || w->current == nullptr) {
        return &baf_gc_top;
    }
    return &w->current->roots;
}

void baf_gc_push_frame(BafGcFrame* frame) {
    BafGcFrame** top = baf_gc_top_slot();
    frame->prev = *top;
    *top = frame;
}

void baf_gc_pop_frame(BafGcFrame* frame) {
    if (frame != nullptr) {
        *baf_gc_top_slot() = frame->prev;
    }
}

void* baf_gc_alloc(const BafTypeDesc* desc) {
    if (!baf_rt_threaded) {
        if (desc != nullptr && desc == baf_gc_fast.desc && baf_gc_fast.cur < baf_gc_fast.end) {
            void* ptr = baf_gc_fast.cur;
            baf_gc_fast.cur += (1ULL << baf_gc_detail::g_fast_slot_shift);
            return ptr;
        }
        return baf_gc_alloc_slow(desc);
    }

    if (desc != nullptr && desc->size <= baf_gc_detail::kMaxSmallSingleBytes) {
        baf_gc_detail::ThreadGcCache* tc = baf_thread_detail::current_gc_cache();
        if (__builtin_expect(!baf_thread_detail::stop_requested() && tc->pending_bytes < tc->budget_bytes, 1)) {
            for (uint64_t i = 0; i < baf_gc_detail::kThreadObjCacheSlots; ++i) {
                if (tc->obj_descs[i] == desc) {
                    baf_gc_detail::GcSpan* s = tc->obj_spans[i];
                    void* ptr = nullptr;
                    uint32_t slot = 0;
                    if (s->free_list != nullptr) {
                        ptr = s->free_list;
                        s->free_list = *reinterpret_cast<void**>(ptr);
                        slot = static_cast<uint32_t>(
                            (reinterpret_cast<uintptr_t>(ptr) - s->data_base) >> s->slot_shift);
                        baf_gc_detail::zero_fast(ptr, desc->size);
                    } else if (s->free_cursor < s->capacity) {
                        slot = s->free_cursor++;
                        ptr = reinterpret_cast<void*>(
                            s->data_base + (static_cast<uintptr_t>(slot) << s->slot_shift));
                    } else {
                        tc->obj_descs[i] = nullptr;
                        tc->obj_spans[i] = nullptr;
                        break;
                    }
                    baf_gc_detail::set_bit(s->alloc_bits, slot);
                    ++s->live_count;
                    __atomic_store_n(&tc->pending_objs, tc->pending_objs + 1, __ATOMIC_RELAXED);
                    __atomic_store_n(&tc->pending_bytes, tc->pending_bytes + s->payload_bytes,
                                     __ATOMIC_RELAXED);
                    if (!baf_gc_detail::span_has_free(s)) {
                        tc->obj_descs[i] = nullptr;
                        tc->obj_spans[i] = nullptr;
                    }
                    return ptr;
                }
            }
        }
    }
    return baf_gc_alloc_slow(desc);
}

bool baf_rt_is_threaded(void) {
    return baf_rt_threaded;
}

void baf_task_safepoint(void) {
    if (__builtin_expect(
            __atomic_load_n(&baf_thread_detail::stop_requested_flag, __ATOMIC_ACQUIRE) != 0, 0)) {
        if (baf_thread_detail::hooks.park_for_gc != nullptr) {
            baf_thread_detail::hooks.park_for_gc();
        }
    }
}

int64_t baf_time_monotonic_ns(void) {
    struct timespec ts{};
    if (__builtin_expect(baf_vdso_clock_gettime != nullptr, 1)) {
        if (__builtin_expect(baf_vdso_clock_gettime(CLOCK_MONOTONIC, &ts) == 0, 1)) {
            return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + static_cast<int64_t>(ts.tv_nsec);
        }
    }
    (void)baf_sys_detail::syscall(SYS_clock_gettime, CLOCK_MONOTONIC,
                                  reinterpret_cast<uint64_t>(&ts));
    return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + static_cast<int64_t>(ts.tv_nsec);
}

} // extern "C"
