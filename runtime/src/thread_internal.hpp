#pragma once

#include "baf_runtime.h"

#include <cstdint>

extern "C" bool baf_rt_threaded;

namespace baf_gc_detail {
struct ThreadGcCache;
}

namespace baf_sync_detail {
void mutex_lock_slow(BafMutex* m);
void mutex_unlock_slow(BafMutex* m, int32_t next);
void wg_add_slow(BafWaitGroup* wg, uint64_t state, int64_t delta);
} // namespace baf_sync_detail

namespace baf_thread_detail {

struct PollDesc;

void* map_stack(uint64_t size, uint64_t guard_size);
bool set_thread_pointer(void* ptr);
int64_t clone_thread(uint64_t flags, void* stack, int32_t* tid, void* tls, void (*entry)());
void ctx_switch(void** from_sp, void* to_sp);
void* init_context(void* stack_top, void (*entry)());
uint32_t cpu_count();
void futex_wait(int32_t* word, int32_t expected, bool private_word = true);
void futex_wake(int32_t* word, int32_t count);
[[noreturn]] void exit_thread();

PollDesc* netpoll_open(int64_t fd, bool want_write = false);
bool netpoll_enable_write(PollDesc* pd, int64_t fd);
int32_t netpoll_wait_read(PollDesc* pd);
int32_t netpoll_wait_write(PollDesc* pd);
void netpoll_close(PollDesc* pd, int64_t fd);
void netpoll_free(PollDesc* pd);

int32_t task_check_cancel();

void task_futex_wait(int32_t* word, int32_t expected);
void task_futex_wake(int32_t* word, int32_t count);
void task_sleep_ns(int64_t ns);
bool task_can_spin();
inline int64_t task_monotonic_ns() { return baf_time_monotonic_ns(); }
void task_sem_acquire(uint32_t* addr, bool lifo);
void task_sem_release(uint32_t* addr);

class Mutex {
public:
    void lock() { lock(state_); }
    void unlock() { unlock(state_); }

private:
    friend class Lock;

    static void lock(int32_t& state) {
        if (try_lock(state)) {
            return;
        }
        // Let a short critical section finish before parking in the kernel.
        for (int i = 0; i < kSpinLimit; ++i) {
            if (__atomic_load_n(&state, __ATOMIC_RELAXED) == 0 && try_lock(state)) {
                return;
            }
#if defined(__x86_64__)
            __builtin_ia32_pause();
#elif defined(__aarch64__)
            asm volatile("yield");
#endif
        }
        while (__atomic_exchange_n(&state, 2, __ATOMIC_ACQUIRE) != 0) {
            futex_wait(&state, 2);
        }
    }

    static void unlock(int32_t& state) {
        if (__atomic_exchange_n(&state, 0, __ATOMIC_RELEASE) == 2) {
            futex_wake(&state, 1);
        }
    }

    static constexpr int kSpinLimit = 32;

    static bool try_lock(int32_t& state) {
        int32_t unlocked = 0;
        return __atomic_compare_exchange_n(&state, &unlocked, 1, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
    }

    int32_t state_ = 0;
};

class Lock {
public:
    explicit Lock(Mutex& mutex, bool needed = true) : Lock(mutex.state_, needed) {}
    explicit Lock(int32_t& state, bool needed = true) : state_(needed ? &state : nullptr) {
        if (state_ != nullptr) {
            Mutex::lock(*state_);
        }
    }
    ~Lock() {
        if (state_ != nullptr) {
            Mutex::unlock(*state_);
        }
    }
    Lock(const Lock&) = delete;
    Lock& operator=(const Lock&) = delete;

private:
    int32_t* state_;
};

// Serializes heap access. If a collector is waiting, the caller parks first.
class HeapAccess {
public:
    HeapAccess();
    ~HeapAccess();
    HeapAccess(const HeapAccess&) = delete;
    HeapAccess& operator=(const HeapAccess&) = delete;

private:
    bool active_;
};

struct __attribute__((visibility("hidden"))) TaskHeader {
    BafGcFrame* roots;
};

struct __attribute__((visibility("hidden"))) WorkerHeader {
    WorkerHeader* self;
    TaskHeader* current;
    baf_gc_detail::ThreadGcCache* gc_cache;
};

struct __attribute__((visibility("hidden"))) TaskHooks {
    void (*heap_access_enter)();
    void (*heap_access_exit)();
    void (*for_each_gc_cache)(void (*fn)(baf_gc_detail::ThreadGcCache*));
    void (*sum_gc_pending)(uint64_t* objs_out, uint64_t* bytes_out);
    void (*stop_world)();
    void (*resume_world)();
    uint32_t (*gc_worker_count)();
    void (*prepare_gc_workers)(uint32_t desired);
    void (*run_gc_parallel)(void (*fn)(uint32_t worker_id, void* ctx), void* ctx, bool wake_idle);
    void (*collect_heap_parallel)(bool lazy_sweep);
    void (*shutdown_parallel_gc)();
    void (*mark_task_roots)(BafGcMarkCb mark, void* ctx);
    void (*shutdown_task_resources)();
    void (*park_for_gc)();
    void (*set_gc_reclaiming)(bool reclaiming);
    void (*task_futex_wait)(int32_t* word, int32_t expected);
    void (*task_futex_wake)(int32_t* word, int32_t count);
    void (*task_sleep_ns)(int64_t ns);
    bool (*task_can_spin)();
    void (*task_sem_acquire)(uint32_t* addr, bool lifo);
    void (*task_sem_release)(uint32_t* addr);
    void (*task_block_begin)();
    void (*task_block_end)();
};

extern int32_t stop_requested_flag;
extern TaskHooks hooks;

inline WorkerHeader* current_worker_header() {
    WorkerHeader* worker;
#if defined(__x86_64__)
    asm volatile("mov %%fs:0, %0" : "=r"(worker));
#elif defined(__aarch64__)
    asm volatile("mrs %0, tpidr_el0" : "=r"(worker));
#endif
    return worker;
}

inline bool stop_requested() {
    return __atomic_load_n(&stop_requested_flag, __ATOMIC_RELAXED) != 0;
}

inline baf_gc_detail::ThreadGcCache* current_gc_cache() {
    return current_worker_header()->gc_cache;
}

void for_each_thread_gc_cache(void (*fn)(baf_gc_detail::ThreadGcCache*));
void sum_thread_gc_pending(uint64_t* objs_out, uint64_t* bytes_out);

void stop_world();
void resume_world();
uint32_t gc_worker_count();
void run_gc_parallel(void (*fn)(uint32_t worker_id, void* ctx), void* ctx, bool wake_idle);

inline void task_block_begin() {
    if (baf_rt_threaded && hooks.task_block_begin != nullptr) {
        hooks.task_block_begin();
    }
}

inline void task_block_end() {
    if (baf_rt_threaded && hooks.task_block_end != nullptr) {
        hooks.task_block_end();
    }
}

} // namespace baf_thread_detail
