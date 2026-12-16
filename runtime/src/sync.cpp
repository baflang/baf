#include "baf_runtime.h"
#include "thread_internal.hpp"

#include <cstdint>

static_assert(sizeof(BafMutex) == 8, "BafMutex size must match Baf struct layout");
static_assert(sizeof(BafRWMutex) == 24, "BafRWMutex size must match Baf struct layout");
static_assert(sizeof(BafWaitGroup) == 16, "BafWaitGroup size must match Baf struct layout");

namespace {

constexpr int kSpinLimit = 32;
constexpr int32_t kFutexWakeAll = 0x7fffffff;

constexpr int32_t kMutexLocked = 1 << 0;
constexpr int32_t kMutexWoken = 1 << 1;
constexpr int32_t kMutexStarving = 1 << 2;
constexpr int32_t kMutexWaiterShift = 3;
constexpr int64_t kStarvationThresholdNs = 1000000; // 1 ms

inline void cpu_pause() {
#if defined(__x86_64__)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    asm volatile("yield");
#endif
}

inline bool try_lock_word(int32_t* state) {
    int32_t zero = 0;
    return __atomic_compare_exchange_n(state, &zero, 1, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}

void gc_safe_lock(int32_t* state) {
    if (try_lock_word(state)) {
        return;
    }
    for (int i = 0; i < kSpinLimit; ++i) {
        if (__atomic_load_n(state, __ATOMIC_RELAXED) == 0 && try_lock_word(state)) {
            return;
        }
        cpu_pause();
    }
    while (__atomic_exchange_n(state, 2, __ATOMIC_ACQUIRE) != 0) {
        baf_thread_detail::task_futex_wait(state, 2);
    }
}

void gc_safe_unlock(int32_t* state) {
    if (__atomic_exchange_n(state, 0, __ATOMIC_RELEASE) == 2) {
        baf_thread_detail::task_futex_wake(state, 1);
    }
}

void panic_cstr(const char* msg) {
    int64_t len = 0;
    while (msg[len] != '\0') {
        ++len;
    }
    baf_rt_panic_str(msg, len);
}

} // namespace

namespace baf_sync_detail {

[[gnu::noinline, gnu::cold]] void mutex_lock_slow(BafMutex* m) {
    int64_t wait_start_time = 0;
    bool starving = false;
    bool awoke = false;
    int iter = 0;
    int32_t old = __atomic_load_n(&m->state, __ATOMIC_RELAXED);
    for (;;) {
        if ((old & (kMutexLocked | kMutexStarving)) == kMutexLocked &&
            iter < 4 && baf_thread_detail::task_can_spin()) {
            if (!awoke && (old & kMutexWoken) == 0 && (old >> kMutexWaiterShift) != 0) {
                int32_t expected = old;
                if (__atomic_compare_exchange_n(&m->state, &expected, old | kMutexWoken, false,
                                                __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
                    awoke = true;
                }
            }
            for (int s = 0; s < 30; ++s) {
                cpu_pause();
            }
            ++iter;
            old = __atomic_load_n(&m->state, __ATOMIC_RELAXED);
            continue;
        }

        int32_t desired = old;
        if ((old & kMutexStarving) == 0) {
            desired |= kMutexLocked;
        }
        if ((old & (kMutexLocked | kMutexStarving)) != 0) {
            desired += 1 << kMutexWaiterShift;
        }
        if (starving && (old & kMutexLocked) != 0) {
            desired |= kMutexStarving;
        }
        if (awoke) {
            if ((desired & kMutexWoken) == 0) {
                panic_cstr("sync: inconsistent mutex state");
            }
            desired &= ~kMutexWoken;
        }

        int32_t expected = old;
        if (__atomic_compare_exchange_n(&m->state, &expected, desired, false,
                                        __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
            if ((old & (kMutexLocked | kMutexStarving)) == 0) {
                break;
            }
            const bool queue_lifo = (wait_start_time != 0);
            if (wait_start_time == 0) {
                wait_start_time = baf_thread_detail::task_monotonic_ns();
            }
            baf_thread_detail::task_sem_acquire(&m->sema, queue_lifo);
            starving = starving ||
                       (baf_thread_detail::task_monotonic_ns() - wait_start_time > kStarvationThresholdNs);
            old = __atomic_load_n(&m->state, __ATOMIC_RELAXED);
            if ((old & kMutexStarving) != 0) {
                if ((old & (kMutexLocked | kMutexWoken)) != 0 || (old >> kMutexWaiterShift) == 0) {
                    panic_cstr("sync: inconsistent mutex state");
                }
                int32_t delta = kMutexLocked - (1 << kMutexWaiterShift);
                if (!starving || (old >> kMutexWaiterShift) == 1) {
                    delta -= kMutexStarving;
                }
                __atomic_add_fetch(&m->state, delta, __ATOMIC_ACQ_REL);
                break;
            }
            awoke = true;
            iter = 0;
        } else {
            old = expected;
        }
    }
}

[[gnu::noinline, gnu::cold]] void mutex_unlock_slow(BafMutex* m, int32_t next) {
    if (((next + kMutexLocked) & kMutexLocked) == 0) {
        panic_cstr("sync: unlock of unlocked mutex");
    }
    if ((next & kMutexStarving) == 0) {
        int32_t old = next;
        for (;;) {
            if ((old >> kMutexWaiterShift) == 0 ||
                (old & (kMutexLocked | kMutexWoken | kMutexStarving)) != 0) {
                return;
            }
            const int32_t desired = (old - (1 << kMutexWaiterShift)) | kMutexWoken;
            if (__atomic_compare_exchange_n(&m->state, &old, desired, false,
                                            __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
                baf_thread_detail::task_sem_release(&m->sema);
                return;
            }
        }
    } else {
        baf_thread_detail::task_sem_release(&m->sema);
    }
}

[[gnu::noinline, gnu::cold]] void wg_add_slow(BafWaitGroup* wg, uint64_t state, int64_t delta) {
    const int32_t counter = static_cast<int32_t>(state >> 32);
    const uint32_t waiters = static_cast<uint32_t>(state);
    if (counter < 0) {
        panic_cstr("sync: negative WaitGroup counter");
    }
    if (waiters != 0 && delta > 0 && static_cast<int64_t>(counter) == delta) {
        panic_cstr("sync: WaitGroup misuse: add called concurrently with wait");
    }
    if (counter > 0 || waiters == 0) {
        return;
    }
    if (__atomic_load_n(&wg->state, __ATOMIC_ACQUIRE) != state) {
        panic_cstr("sync: WaitGroup misuse: add called concurrently with wait");
    }
    __atomic_store_n(&wg->state, 0, __ATOMIC_RELEASE);
    __atomic_add_fetch(&wg->sem, 1, __ATOMIC_RELEASE);
    baf_thread_detail::task_futex_wake(&wg->sem, kFutexWakeAll);
}

} // namespace baf_sync_detail

extern "C" {

void baf_sync_mutex_lock_slow(BafMutex* m) {
    baf_sync_detail::mutex_lock_slow(m);
}

void baf_sync_rwmutex_rlock(BafRWMutex* rw) {
    gc_safe_lock(&rw->mutex);
    bool waited = false;
    while (rw->state < 0 || rw->writer_waiters > 0) {
        if (!waited) {
            ++rw->reader_waiters;
            waited = true;
        }
        const int32_t seq = __atomic_load_n(&rw->reader_sem, __ATOMIC_ACQUIRE);
        gc_safe_unlock(&rw->mutex);
        baf_thread_detail::task_futex_wait(&rw->reader_sem, seq);
        gc_safe_lock(&rw->mutex);
    }
    if (waited) {
        --rw->reader_waiters;
    }
    ++rw->state;
    gc_safe_unlock(&rw->mutex);
}

void baf_sync_rwmutex_runlock(BafRWMutex* rw) {
    gc_safe_lock(&rw->mutex);
    if (rw->state <= 0) {
        gc_safe_unlock(&rw->mutex);
        panic_cstr("sync: runlock of unlocked rwmutex");
    }
    --rw->state;
    const bool wake_writer = (rw->state == 0 && rw->writer_waiters > 0);
    if (wake_writer) {
        __atomic_add_fetch(&rw->writer_sem, 1, __ATOMIC_RELEASE);
    }
    gc_safe_unlock(&rw->mutex);
    if (wake_writer) {
        baf_thread_detail::task_futex_wake(&rw->writer_sem, 1);
    }
}

void baf_sync_rwmutex_lock(BafRWMutex* rw) {
    gc_safe_lock(&rw->mutex);
    bool waited = false;
    while (rw->state != 0) {
        if (!waited) {
            ++rw->writer_waiters;
            waited = true;
        }
        const int32_t seq = __atomic_load_n(&rw->writer_sem, __ATOMIC_ACQUIRE);
        gc_safe_unlock(&rw->mutex);
        baf_thread_detail::task_futex_wait(&rw->writer_sem, seq);
        gc_safe_lock(&rw->mutex);
    }
    if (waited) {
        --rw->writer_waiters;
    }
    rw->state = -1;
    gc_safe_unlock(&rw->mutex);
}

void baf_sync_rwmutex_unlock(BafRWMutex* rw) {
    gc_safe_lock(&rw->mutex);
    if (rw->state != -1) {
        gc_safe_unlock(&rw->mutex);
        panic_cstr("sync: unlock of unlocked rwmutex");
    }
    rw->state = 0;
    const bool wake_writer = (rw->writer_waiters > 0);
    const bool wake_readers = (!wake_writer && rw->reader_waiters > 0);
    if (wake_writer) {
        __atomic_add_fetch(&rw->writer_sem, 1, __ATOMIC_RELEASE);
    } else if (wake_readers) {
        __atomic_add_fetch(&rw->reader_sem, 1, __ATOMIC_RELEASE);
    }
    gc_safe_unlock(&rw->mutex);
    if (wake_writer) {
        baf_thread_detail::task_futex_wake(&rw->writer_sem, 1);
    } else if (wake_readers) {
        baf_thread_detail::task_futex_wake(&rw->reader_sem, kFutexWakeAll);
    }
}

void baf_sync_wg_wait(BafWaitGroup* wg) {
    for (;;) {
        uint64_t state = __atomic_load_n(&wg->state, __ATOMIC_ACQUIRE);
        const int32_t counter = static_cast<int32_t>(state >> 32);
        if (counter == 0) {
            return;
        }
        const int32_t seq = __atomic_load_n(&wg->sem, __ATOMIC_ACQUIRE);
        if (__atomic_compare_exchange_n(&wg->state, &state, state + 1, false,
                                          __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
            for (;;) {
                baf_thread_detail::task_futex_wait(&wg->sem, seq);
                if (__atomic_load_n(&wg->sem, __ATOMIC_ACQUIRE) != seq) {
                    break;
                }
                const uint64_t cur = __atomic_load_n(&wg->state, __ATOMIC_ACQUIRE);
                if (static_cast<int32_t>(cur >> 32) == 0) {
                    break;
                }
            }
            return;
        }
    }
}

} // extern "C"
