#include "gc_internal.hpp"
#include "sys_internal.hpp"
#include "thread_internal.hpp"

#include <cerrno>
#include <sys/syscall.h>
#include <time.h>

extern "C" {
bool baf_rt_threaded = false;
uint8_t baf_empty_slice_sentinel = 0;
}

namespace baf_thread_detail {

alignas(64) int32_t stop_requested_flag = 0;
TaskHooks hooks = {};

HeapAccess::HeapAccess() : active_(baf_rt_threaded && hooks.heap_access_enter != nullptr) {
    if (active_) {
        hooks.heap_access_enter();
    }
}

HeapAccess::~HeapAccess() {
    if (active_ && hooks.heap_access_exit != nullptr) {
        hooks.heap_access_exit();
    }
}

void for_each_thread_gc_cache(void (*fn)(baf_gc_detail::ThreadGcCache*)) {
    if (baf_rt_threaded && hooks.for_each_gc_cache != nullptr) {
        hooks.for_each_gc_cache(fn);
    }
}

void sum_thread_gc_pending(uint64_t* objs_out, uint64_t* bytes_out) {
    if (baf_rt_threaded && hooks.sum_gc_pending != nullptr) {
        hooks.sum_gc_pending(objs_out, bytes_out);
        return;
    }
    *objs_out = 0;
    *bytes_out = 0;
}

void stop_world() {
    if (baf_rt_threaded && hooks.stop_world != nullptr) {
        hooks.stop_world();
    }
}

void resume_world() {
    if (baf_rt_threaded && hooks.resume_world != nullptr) {
        hooks.resume_world();
    }
}

uint32_t running_workers() {
    if (baf_rt_threaded && hooks.running_workers != nullptr) {
        return hooks.running_workers();
    }
    return 1;
}

void task_sleep_ns(int64_t ns) {
    if (ns <= 0) {
        return;
    }
    if (baf_rt_threaded && hooks.task_sleep_ns != nullptr) {
        hooks.task_sleep_ns(ns);
        return;
    }
    struct timespec req{};
    struct timespec rem{};
    req.tv_sec = ns / 1000000000LL;
    req.tv_nsec = ns % 1000000000LL;
    while (baf_sys_detail::syscall(SYS_nanosleep, reinterpret_cast<uint64_t>(&req),
                                   reinterpret_cast<uint64_t>(&rem)) == -EINTR) {
        req = rem;
    }
}

} // namespace baf_thread_detail

extern "C" {

void baf_task_futex_wait(int32_t* word, int32_t expected) {
    if (baf_rt_threaded && baf_thread_detail::hooks.task_futex_wait != nullptr) {
        baf_thread_detail::hooks.task_futex_wait(word, expected);
        return;
    }
    baf_thread_detail::futex_wait(word, expected);
}

void baf_task_futex_wake(int32_t* word, int32_t count) {
    if (baf_rt_threaded && baf_thread_detail::hooks.task_futex_wake != nullptr) {
        baf_thread_detail::hooks.task_futex_wake(word, count);
        return;
    }
    baf_thread_detail::futex_wake(word, count);
}

bool baf_task_can_spin() {
    if (baf_rt_threaded && baf_thread_detail::hooks.task_can_spin != nullptr) {
        return baf_thread_detail::hooks.task_can_spin();
    }
    return false;
}

void baf_task_sem_acquire(uint32_t* addr, bool lifo) {
    if (baf_rt_threaded && baf_thread_detail::hooks.task_sem_acquire != nullptr) {
        baf_thread_detail::hooks.task_sem_acquire(addr, lifo);
        return;
    }
    for (;;) {
        uint32_t v = __atomic_load_n(addr, __ATOMIC_ACQUIRE);
        if (v > 0 && __atomic_compare_exchange_n(addr, &v, v - 1, false,
                                                 __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
            return;
        }
        baf_thread_detail::futex_wait(reinterpret_cast<int32_t*>(addr), 0);
    }
}

void baf_task_sem_release(uint32_t* addr) {
    if (baf_rt_threaded && baf_thread_detail::hooks.task_sem_release != nullptr) {
        baf_thread_detail::hooks.task_sem_release(addr);
        return;
    }
    __atomic_add_fetch(addr, 1, __ATOMIC_RELEASE);
    baf_thread_detail::futex_wake(reinterpret_cast<int32_t*>(addr), 1);
}

} // extern "C"

namespace baf_gc_detail {

namespace {
void* const* const* standalone_global_roots = nullptr;
uint64_t standalone_global_root_count = 0;

void mark_standalone_global_roots(BafGcMarkCb mark, void* ctx) {
    for (uint64_t i = 0; i < standalone_global_root_count; ++i) {
        mark(*standalone_global_roots[i], ctx);
    }
}
} // namespace

extern "C" void baf_gc_register_globals(void* const* const* roots, uint64_t count) {
    standalone_global_roots = roots;
    standalone_global_root_count = count;
    baf_thread_detail::hooks.mark_task_roots = mark_standalone_global_roots;
}

void shutdown_task_resources() {
    if (baf_rt_threaded && baf_thread_detail::hooks.shutdown_task_resources != nullptr) {
        baf_thread_detail::hooks.shutdown_task_resources();
    }
}

void mark_task_roots(BafGcMarkCb mark, void* ctx) {
    if (baf_thread_detail::hooks.mark_task_roots != nullptr) {
        baf_thread_detail::hooks.mark_task_roots(mark, ctx);
    }
}

void mark_open_roots(BafGcMarkCb mark, void* ctx) {
    if (baf_thread_detail::hooks.mark_open_roots != nullptr) {
        baf_thread_detail::hooks.mark_open_roots(mark, ctx);
        return;
    }
    mark_task_roots(mark, ctx);
}

uint64_t scan_parked_tasks(uint64_t max_tasks) {
    if (baf_thread_detail::hooks.scan_parked_tasks != nullptr) {
        return baf_thread_detail::hooks.scan_parked_tasks(max_tasks);
    }
    return 0;
}

bool task_scans_pending() {
    return baf_thread_detail::hooks.task_scans_pending != nullptr && baf_thread_detail::hooks.task_scans_pending();
}

} // namespace baf_gc_detail
