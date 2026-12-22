#include "gc_internal.hpp"
#include "sys_internal.hpp"
#include "thread_internal.hpp"
#include "trace_internal.hpp"

#include <cerrno>
#include <linux/sched.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>

namespace baf_thread_detail {

struct PollDesc {
    Mutex mutex;
    uint32_t read_ready;
    uint32_t write_ready;
    int32_t write_registered;
    bool closing;
    void* read_waiters;
    void* write_waiters;
    PollDesc* free_next;
};

} // namespace baf_thread_detail

namespace {

using namespace baf_thread_detail;
using baf_sys_detail::syscall;

#if defined(__x86_64__)
#define BAF_SEGMENTED_STACKS 1
#else
#define BAF_SEGMENTED_STACKS 0
#endif

// On x86-64, task stacks are chains of segments. Every compiled function
// (Baf code and the runtime alike, built with LLVM's split-stack prologue)
// starts by comparing its stack pointer, less its frame, with the limit at
// %fs:112. When the frame would not fit, the prologue calls __morestack,
// which runs the rest of the function on the next segment and switches back
// when it returns. A task starts on one small segment. Each new segment is at
// least twice the size of the one before, and stays cached on the task after
// the call that needed it returns, so a call that crosses the same boundary
// again only switches the stack pointer. Spare segments go back to the
// worker's pool when the task parks. Segments need no guard pages and no
// memory mappings of their own.
//
// The bottom kSegReserve bytes of a segment lie below its limit. They hold
// the segment header and leave room for the frames LLVM lets a small function
// place below the limit, for __morestack's frame record, and for the few
// routines that run without a check (context switches, signal handlers,
// functions that preserve r10 for their callers).
//
// On aarch64, where LLVM has no split-stack prologues, task stacks grow on
// demand instead. Each reserves kTaskStackBytes of address space
// but starts with only its top kTaskWarmBytes accessible; the rest faults like
// a guard page. When a task touches the next page down, the fault handler
// opens kTaskGrowBytes more and the task carries on. Compiled code probes each
// page of a large frame, so a task always grows one page at a time and running
// past the limit lands in the bottom kGuardBytes, which report a stack
// overflow. A finished task gives the pages it grew back to the kernel, so a
// cached stack holds no more than a shallow task touches, and a task that
// stays shallow costs no system call beyond its first mapping.
//
// Stacks never move: GC frames and stack-allocated values point into them.
constexpr uint64_t kTaskStackBytes = 64 * 1024 * 1024;
constexpr uint64_t kGuardBytes = 4 * 1024;
[[maybe_unused]] constexpr uint64_t kTaskMappingBytes = kTaskStackBytes + kGuardBytes;
constexpr uint64_t kTaskWarmBytes = 64 * 1024;
constexpr uint64_t kTaskGrowBytes = 1024 * 1024;
static_assert(kTaskWarmBytes < kTaskStackBytes, "warm region must fit in the stack");

struct StackSeg {
    StackSeg* prev;    // 0: the segment the stack continues from, or null
    StackSeg* next;    // 8: cached segment the stack continues on, or null
    uintptr_t guard;   // 16: the stack limit while running on this segment
    uintptr_t top;     // 24: one past the highest byte
    uintptr_t old_sp;  // 32: __morestack's frame record on prev
    uint64_t size;     // 40
    uint32_t cls;      // 48
    uint32_t pad;
    uint64_t pad2;
};
static_assert(sizeof(StackSeg) == 64, "StackSeg is a 64-byte header");
static_assert(__builtin_offsetof(StackSeg, next) == 8 && __builtin_offsetof(StackSeg, guard) == 16 &&
                  __builtin_offsetof(StackSeg, top) == 24 && __builtin_offsetof(StackSeg, old_sp) == 32,
              "__morestack uses these offsets");

constexpr uint32_t kSegMinShift = 10; // 1 KiB, the smallest class
constexpr uint32_t kSegMaxShift = 26; // 64 MiB
constexpr uint32_t kSegClasses = kSegMaxShift - kSegMinShift + 1;
#if BAF_SEGMENTED_STACKS
constexpr uint64_t kSegReserve = 512;
// A new task's first segment.
constexpr uint32_t kFirstSegShift = 11;
// Classes below this are carved from shared chunks and never unmapped.
constexpr uint32_t kSegMappedShift = 16;
constexpr uint64_t kSegChunkBytes = 256 * 1024;
constexpr uint16_t kSegCacheSmall = 32;
constexpr uint16_t kSegCacheLarge = 2;
constexpr uint32_t kSegGlobalLarge = 4;
#endif

constexpr uint64_t kWorkerStackBytes = 64 * 1024;
constexpr uint64_t kWorkerMappingBytes = kWorkerStackBytes + kGuardBytes;

// Room for the kernel's signal frame, which holds the full vector register
// state (several KiB with AVX-512 or AMX), plus the handler.
constexpr uint64_t kSigStackBytes = 64 * 1024;
constexpr uint64_t kSigMappingBytes = kSigStackBytes + kGuardBytes;

constexpr uint64_t kCloneFlags = CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD |
                                 CLONE_SYSVSEM | CLONE_SETTLS | CLONE_PARENT_SETTID | CLONE_CHILD_CLEARTID;

constexpr uint32_t kLocalQueueCap = 256; // Power of 2.
constexpr uint32_t kLocalQueueMask = kLocalQueueCap - 1;
constexpr uint32_t kEpollBatch = 128;
constexpr uint32_t kWaitBuckets = 251;
constexpr uint32_t kMaxCachedTasksLocal = 64;
constexpr uint32_t kTaskCacheBatch = 32;
constexpr uint32_t kMaxCachedTasksGlobal = 4096;
constexpr uint32_t kMaxOsWorkers = 128;

constexpr int32_t kWorkerRunning = 0;
constexpr int32_t kWorkerBlocked = 1;

constexpr int32_t kParkNone = 0;
constexpr int32_t kParkRegistering = 1;
constexpr int32_t kParkWaiting = 2;
constexpr int32_t kParkWokenDuringReg = 3;
constexpr int32_t kParkWoken = 4;

constexpr uint8_t kWakeNone = 0;
constexpr uint8_t kWakePoll = 1;
constexpr uint8_t kWakeOther = 2;

struct Task;

struct CancelNode {
    Mutex mutex;
    CancelNode* parent;
    CancelNode* first_child;
    CancelNode* prev_sibling;
    CancelNode* next_sibling;
    int64_t deadline_ns; // 0 = no deadline
    int32_t state;       // BAF_CANCEL_NONE / BAF_CANCEL_CANCELED / BAF_CANCEL_DEADLINE
    bool shielded;
};

struct Task {
    BafGcFrame* roots;
    void* sp;
    void* stack;
    BafTaskFn fn;
    void* env;
    Task* all_prev;
    Task* all_next;
    Task* queue_next;
    void* wait_addr;
    int64_t sleep_deadline;
    bool is_main;
    bool in_timer_heap;
    uint32_t timer_index;
    CancelNode* cancel_node;
    int32_t park_state;
    PollDesc* wait_pd;
    bool wait_is_write;
    uint8_t wake_kind;
    Task* poll_prev;
    Task* poll_next;
    BafTaskChildFn child_runner;
    void* scope_state;
    void* child_fn;
    // Head of the task's immutable task-local binding list (a managed object).
    // Spawned children copy it; the list is never mutated in place.
    void* locals;
    // Lowest accessible address of the stack; below it the stack faults
    // until the overflow handler opens more.
    uintptr_t stack_low;
    // Segmented stacks: the segment the task runs on, its limit, the first
    // segment (kept while the task is cached) and the bytes of all its
    // segments. The main task runs on the thread's stack: no segments, limit 0.
    StackSeg* seg;
    uintptr_t stack_guard;
    StackSeg* first_seg;
    uint64_t stack_bytes;
    // The collection whose roots this task's frames are in: task_scan_epoch
    // once scanned, plus kScanBusy while being scanned.
    uint64_t scan_epoch;
};

struct Worker {
    Worker* self; // Offset 0 for %fs:0 / tpidr_el0.
    Task* current;
    baf_gc_detail::ThreadGcCache* gc_cache;
    Worker* next;
    Worker* idle_next;
    bool in_idle_list;
    int32_t parked;
    void* sched_sp;
    void* sched_stack;
    void* sig_stack; // Alternate stack the overflow handler runs on.
    Task* park_task;
    void (*park_fn)(Task*, void*);
    void* park_arg;
    Task* deferred_main;
    uint32_t deferred_main_ticks;
    uintptr_t stack_guard; // %fs:112, see WorkerHeader.
    StackSeg* seg_free[kSegClasses];
    uint16_t seg_free_count[kSegClasses];
    alignas(64) uint32_t q_head;
    alignas(64) uint32_t q_tail;
    Task* q_ring[kLocalQueueCap];
    Task* local_free_head;
    uint32_t local_free_count;
    uint32_t sched_tick;
    uint32_t rng_state;
    int32_t tid;
    int32_t id;
    bool is_main_worker;
    alignas(64) int32_t state;
    alignas(64) int64_t live_delta;
    baf_gc_detail::ThreadGcCache gc_cache_storage;
};

static_assert(__builtin_offsetof(Task, roots) == __builtin_offsetof(TaskHeader, roots),
              "Task::roots offset must match TaskHeader");
static_assert(__builtin_offsetof(Worker, self) == __builtin_offsetof(WorkerHeader, self),
              "Worker::self offset must match WorkerHeader");
static_assert(__builtin_offsetof(Worker, current) == __builtin_offsetof(WorkerHeader, current),
              "Worker::current offset must match WorkerHeader");
static_assert(__builtin_offsetof(Worker, gc_cache) == __builtin_offsetof(WorkerHeader, gc_cache),
              "Worker::gc_cache offset must match WorkerHeader");
static_assert(__builtin_offsetof(Worker, stack_guard) == kStackGuardOffset,
              "Worker::stack_guard must sit at the split-stack limit slot");

struct WaitBucket {
    Mutex lock;
    Task* head;
    Task* tail;
};

struct PollSlab {
    PollSlab* next;
    uint64_t bytes;
};

// Global scheduler state.
Worker main_worker{};
Task main_task{};

Mutex workers_mutex;
Worker* all_workers = &main_worker;
Worker* worker_vec[kMaxOsWorkers] = {};
uint32_t worker_vec_len = 0;
uint32_t target_workers = 4;
uint32_t num_workers_created = 1;
int32_t active_nonblocked_workers = 1;

Mutex tasks_mutex;
Task* all_tasks = &main_task;

// Deferred root scanning. A task's frames change only while it runs, so the
// opening pause scans just the running tasks and leaves the rest here. Markers
// walk them from scan_cursor, and a worker scans a task that is still
// unscanned before resuming it. Either way the scan sees the frames as they
// were when the cycle opened, which is what snapshot marking needs. New tasks
// join the list at its head, behind the cursor, already marked as scanned.
constexpr uint64_t kScanBusy = 1;
uint64_t task_scan_epoch = 0;  // Even. Advanced by the opening pause.
Task* scan_cursor = nullptr;   // Next task for the markers. Written under tasks_mutex.
int64_t task_scans_inflight = 0;

Mutex global_q_mutex;
Task* global_q_head = nullptr;
Task* global_q_tail = nullptr;
uint64_t global_q_len = 0;

Mutex idle_mutex;
Worker* idle_head = nullptr;
int32_t idle_count = 0;
alignas(64) int32_t spinning_workers = 0;

Task* main_ready = nullptr;

// Whether the main task runs only on the main worker, whose thread it started
// on. Unpinned, any worker runs it like any other task, so a task blocked in
// a system call on the main worker's thread cannot hold it up. It is pinned
// from startup until it first spawns a task, and again from baf_task_drain
// on, so that shutdown runs on the main thread: shutdown waits for the other
// worker threads to exit. Only the main task changes it, while it runs.
bool main_pinned = true;

inline bool main_pinned_now(const Task* t) {
    return t->is_main && __atomic_load_n(&main_pinned, __ATOMIC_ACQUIRE);
}

Mutex free_tasks_mutex;
Task* global_free_tasks = nullptr;
uint32_t global_free_count = 0;

// Stop-the-world GC coordination.
Mutex world_mutex;
alignas(64) int32_t world_changed = 0;
void* const* const* global_roots = nullptr;
uint64_t global_root_count = 0;

// Drain coordination.
Mutex drain_mutex;
Task* drain_waiter = nullptr;
alignas(64) int32_t drain_active = 0;

// Shutdown flag.
bool shutting_down = false;

// Epoll netpoller.
int64_t epfd = -1;
int64_t wake_efd = -1;
int32_t poller_active = 0;
int32_t idle_reclaimer_active = 0;
int32_t poller_handoff = 0; // An idle worker has been woken to take over polling.
Worker* poller_worker = nullptr;
int32_t poller_wake_pending = 0;
alignas(64) int64_t netpoll_open_count = 0;

Mutex g_poll_mutex;
PollDesc* g_poll_free = nullptr;
PollSlab* g_poll_slabs = nullptr;

// Wait table for task-level futexes.
WaitBucket wait_buckets[kWaitBuckets] = {};

// Timer min-heap.
Mutex timer_mutex;
Task** timer_heap = nullptr;
uint32_t timer_len = 0;
uint32_t timer_cap = 0;

inline Worker* current_worker() {
    Worker* worker;
#if defined(__x86_64__)
    asm volatile("mov %%fs:0, %0" : "=r"(worker));
#elif defined(__aarch64__)
    asm volatile("mrs %0, tpidr_el0" : "=r"(worker));
#endif
    return worker;
}

inline void cpu_pause_sched() {
#if defined(__x86_64__)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    asm volatile("yield");
#endif
}

// --- Stack segment pool ---

#if BAF_SEGMENTED_STACKS

Mutex seg_mutex;
StackSeg* seg_global[kSegClasses] = {};
uint32_t seg_global_count[kSegClasses] = {};
uint8_t* seg_chunk = nullptr;
uint64_t seg_chunk_left = 0;

inline uint16_t seg_cache_cap(uint32_t cls) {
    return cls + kSegMinShift < kSegMappedShift ? kSegCacheSmall : kSegCacheLarge;
}

// The smallest class that holds bytes, or kSegClasses if none does.
inline uint32_t seg_class_for(uint64_t bytes) {
    uint32_t shift = kSegMinShift;
    while (shift <= kSegMaxShift && (uint64_t{1} << shift) < bytes) {
        ++shift;
    }
    return shift - kSegMinShift;
}

StackSeg* alloc_seg(Worker* w, uint32_t cls) {
    StackSeg* s = nullptr;
    if (w != nullptr && w->seg_free[cls] != nullptr) {
        s = w->seg_free[cls];
        w->seg_free[cls] = s->next;
        --w->seg_free_count[cls];
    } else {
        const uint64_t size = uint64_t{1} << (cls + kSegMinShift);
        bool mapped = cls + kSegMinShift >= kSegMappedShift;
        {
            Lock lock(seg_mutex);
            if (seg_global[cls] != nullptr) {
                s = seg_global[cls];
                seg_global[cls] = s->next;
                --seg_global_count[cls];
            } else if (!mapped) {
                if (seg_chunk_left < size) {
                    seg_chunk = static_cast<uint8_t*>(baf_sys_mmap(kSegChunkBytes));
                    seg_chunk_left = seg_chunk != nullptr ? kSegChunkBytes : 0;
                }
                if (seg_chunk_left >= size) {
                    s = reinterpret_cast<StackSeg*>(seg_chunk);
                    seg_chunk += size;
                    seg_chunk_left -= size;
                }
            }
        }
        if (s == nullptr && mapped) {
            s = static_cast<StackSeg*>(baf_sys_mmap(size));
        }
        if (s == nullptr) {
            return nullptr;
        }
        s->size = size;
        s->cls = cls;
        s->guard = reinterpret_cast<uintptr_t>(s) + kSegReserve;
        s->top = reinterpret_cast<uintptr_t>(s) + size;
    }
    s->prev = nullptr;
    s->next = nullptr;
    s->old_sp = 0;
    return s;
}

void free_seg(Worker* w, StackSeg* s) {
    const uint32_t cls = s->cls;
    if (w != nullptr && w->seg_free_count[cls] < seg_cache_cap(cls)) {
        s->next = w->seg_free[cls];
        w->seg_free[cls] = s;
        ++w->seg_free_count[cls];
        return;
    }
    {
        Lock lock(seg_mutex);
        if (cls + kSegMinShift < kSegMappedShift || seg_global_count[cls] < kSegGlobalLarge) {
            s->next = seg_global[cls];
            seg_global[cls] = s;
            ++seg_global_count[cls];
            return;
        }
    }
    baf_sys_munmap(s, s->size);
}

// Gives back the segments cached beyond the one t runs on.
inline void release_spare_segs(Worker* w, Task* t) {
    StackSeg* spare = t->seg->next;
    t->seg->next = nullptr;
    while (spare != nullptr) {
        StackSeg* next = spare->next;
        t->stack_bytes -= spare->size;
        free_seg(w, spare);
        spare = next;
    }
}

// Returns a worker's cached segments to the global pool.
void flush_seg_cache(Worker* w) {
    for (uint32_t cls = 0; cls < kSegClasses; ++cls) {
        while (w->seg_free[cls] != nullptr) {
            StackSeg* s = w->seg_free[cls];
            w->seg_free[cls] = s->next;
            --w->seg_free_count[cls];
            free_seg(nullptr, s);
        }
    }
}
#else
void flush_seg_cache(Worker*) {}
#endif

inline int64_t total_live_tasks() {
    int64_t sum = 0;
    const uint32_t nworkers = __atomic_load_n(&worker_vec_len, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < nworkers; ++i) {
        Worker* w = worker_vec[i];
        if (w != nullptr) {
            sum += __atomic_load_n(&w->live_delta, __ATOMIC_ACQUIRE);
        }
    }
    return sum;
}

inline int64_t monotonic_ns() {
    return baf_time_monotonic_ns();
}

inline void notify_world() {
    __atomic_add_fetch(&world_changed, 1, __ATOMIC_SEQ_CST);
    futex_wake(&world_changed, INT32_MAX);
}

void park_gc_loop() {
    while (__atomic_load_n(&stop_requested_flag, __ATOMIC_SEQ_CST) != 0) {
        const int32_t gen = __atomic_load_n(&world_changed, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&stop_requested_flag, __ATOMIC_SEQ_CST) == 0) {
            break;
        }
        futex_wait(&world_changed, gen);
    }
}

void park_worker_for_gc(Worker* w) {
    for (;;) {
        __atomic_store_n(&w->state, kWorkerBlocked, __ATOMIC_SEQ_CST);
        notify_world();
        park_gc_loop();
        __atomic_store_n(&w->state, kWorkerRunning, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&stop_requested_flag, __ATOMIC_SEQ_CST) == 0) {
            return;
        }
    }
}

inline void enter_worker_blocked(Worker* w) {
    __atomic_store_n(&w->state, kWorkerBlocked, __ATOMIC_SEQ_CST);
    if (__builtin_expect(__atomic_load_n(&stop_requested_flag, __ATOMIC_SEQ_CST) != 0, 0)) {
        notify_world();
    }
}

inline void leave_worker_blocked(Worker* w) {
    __atomic_store_n(&w->state, kWorkerRunning, __ATOMIC_SEQ_CST);
    if (__builtin_expect(__atomic_load_n(&stop_requested_flag, __ATOMIC_SEQ_CST) != 0, 0)) {
        park_worker_for_gc(w);
    }
}

void wake_poller() {
    if (wake_efd < 0) {
        return;
    }
    if (__atomic_exchange_n(&poller_wake_pending, 1, __ATOMIC_SEQ_CST) == 0) {
        const uint64_t one = 1;
        (void)syscall(SYS_write, static_cast<uint64_t>(wake_efd),
                      reinterpret_cast<uint64_t>(&one), sizeof(one));
    }
}

void drain_wake_efd() {
    uint64_t val = 0;
    for (;;) {
        const int64_t rc = syscall(SYS_read, static_cast<uint64_t>(wake_efd),
                                   reinterpret_cast<uint64_t>(&val), sizeof(val));
        if (rc == -EINTR) {
            continue;
        }
        break;
    }
    __atomic_store_n(&poller_wake_pending, 0, __ATOMIC_RELEASE);
}

void worker_thread_entry();
void worker_sched_loop(Worker* w);

void spawn_os_worker_locked(bool is_spare) {
    if (worker_vec_len >= kMaxOsWorkers) {
        return;
    }
    if (!is_spare && num_workers_created >= target_workers) {
        return;
    }
    auto* w = static_cast<Worker*>(baf_os_alloc(sizeof(Worker)));
    if (w == nullptr) {
        return;
    }
    void* stack = map_stack(kWorkerMappingBytes, kGuardBytes);
    if (stack == nullptr) {
        baf_os_free(w);
        return;
    }
    w->self = w;
    w->current = nullptr;
    w->gc_cache = &w->gc_cache_storage;
    w->next = all_workers;
    w->idle_next = nullptr;
    w->in_idle_list = false;
    w->parked = 0;
    w->sched_sp = nullptr;
    w->sched_stack = stack;
    w->sig_stack = nullptr;
    w->park_task = nullptr;
    w->park_fn = nullptr;
    w->park_arg = nullptr;
    w->deferred_main = nullptr;
    w->deferred_main_ticks = 0;
    w->q_head = 0;
    w->q_tail = 0;
    w->local_free_head = nullptr;
    w->local_free_count = 0;
    w->sched_tick = 0;
    w->id = static_cast<int32_t>(worker_vec_len);
    w->rng_state = 0x9e3779b9u ^ static_cast<uint32_t>(w->id * 2654435761u);
    if (w->rng_state == 0) {
        w->rng_state = 1;
    }
    w->tid = 0;
    w->is_main_worker = false;
    w->state = kWorkerBlocked;
    w->live_delta = 0;
    w->gc_cache_storage = baf_gc_detail::ThreadGcCache{};

    const int64_t rc = clone_thread(kCloneFlags, static_cast<uint8_t*>(stack) + kWorkerMappingBytes,
                                    &w->tid, w, worker_thread_entry);
    if (rc < 0) {
        baf_sys_munmap(stack, kWorkerMappingBytes);
        baf_os_free(w);
        return;
    }
    __atomic_store_n(&all_workers, w, __ATOMIC_RELEASE);
    const uint32_t idx = worker_vec_len;
    worker_vec[idx] = w;
    __atomic_store_n(&worker_vec_len, idx + 1, __ATOMIC_RELEASE);
    ++num_workers_created;
    __atomic_add_fetch(&active_nonblocked_workers, 1, __ATOMIC_RELAXED);
}

void wake_one_worker(bool allow_spare = false) {
    Worker* to_wake = nullptr;
    {
        Lock lock(idle_mutex);
        if (idle_head != nullptr) {
            to_wake = idle_head;
            idle_head = to_wake->idle_next;
            to_wake->idle_next = nullptr;
            to_wake->in_idle_list = false;
            __atomic_sub_fetch(&idle_count, 1, __ATOMIC_SEQ_CST);
            __atomic_store_n(&to_wake->parked, 0, __ATOMIC_RELEASE);
        }
    }
    if (to_wake != nullptr) {
        futex_wake(&to_wake->parked, 1);
        return;
    }
    {
        Lock lock(workers_mutex);
        const bool need_worker = (!shutting_down) &&
            (num_workers_created < target_workers ||
             (allow_spare && __atomic_load_n(&active_nonblocked_workers, __ATOMIC_ACQUIRE) <= 0));
        if (need_worker) {
            spawn_os_worker_locked(allow_spare && num_workers_created >= target_workers);
            return;
        }
    }
    if (__atomic_load_n(&poller_active, __ATOMIC_SEQ_CST) != 0) {
        wake_poller();
    }
}

void wake_idle_workers(uint64_t count) {
    if (count == 0) {
        return;
    }
    Worker* list[kMaxOsWorkers];
    uint64_t wake_n = 0;
    {
        Lock lock(idle_mutex);
        while (wake_n < count && idle_head != nullptr) {
            Worker* w = idle_head;
            idle_head = w->idle_next;
            w->idle_next = nullptr;
            w->in_idle_list = false;
            __atomic_store_n(&w->parked, 0, __ATOMIC_RELEASE);
            list[wake_n++] = w;
        }
        if (wake_n > 0) {
            __atomic_sub_fetch(&idle_count, static_cast<int32_t>(wake_n), __ATOMIC_SEQ_CST);
        }
    }
    for (uint64_t i = 0; i < wake_n; ++i) {
        futex_wake(&list[i]->parked, 1);
    }
    if (wake_n < count && !shutting_down &&
        __atomic_load_n(&num_workers_created, __ATOMIC_RELAXED) < target_workers) {
        Lock lock(workers_mutex);
        uint64_t spawned = 0;
        while (wake_n + spawned < count && !shutting_down &&
               num_workers_created < target_workers) {
            spawn_os_worker_locked(false);
            ++spawned;
        }
    }
}

void wake_main_worker() {
    bool woke_idle = false;
    {
        Lock lock(idle_mutex);
        if (main_worker.in_idle_list) {
            Worker** link = &idle_head;
            while (*link != nullptr) {
                if (*link == &main_worker) {
                    *link = main_worker.idle_next;
                    main_worker.idle_next = nullptr;
                    main_worker.in_idle_list = false;
                    __atomic_sub_fetch(&idle_count, 1, __ATOMIC_SEQ_CST);
                    __atomic_store_n(&main_worker.parked, 0, __ATOMIC_RELEASE);
                    woke_idle = true;
                    break;
                }
                link = &(*link)->idle_next;
            }
        }
    }
    if (woke_idle) {
        futex_wake(&main_worker.parked, 1);
        return;
    }
    if (__atomic_load_n(&poller_worker, __ATOMIC_SEQ_CST) == &main_worker) {
        wake_poller();
    }
}

void wake_all_workers() {
    Worker* head = nullptr;
    {
        Lock lock(idle_mutex);
        head = idle_head;
        idle_head = nullptr;
        __atomic_store_n(&idle_count, 0, __ATOMIC_SEQ_CST);
        for (Worker* w = head; w != nullptr; w = w->idle_next) {
            w->in_idle_list = false;
            __atomic_store_n(&w->parked, 0, __ATOMIC_RELEASE);
        }
    }
    while (head != nullptr) {
        Worker* next = head->idle_next;
        head->idle_next = nullptr;
        futex_wake(&head->parked, 1);
        head = next;
    }
    if (__atomic_load_n(&poller_active, __ATOMIC_SEQ_CST) != 0) {
        wake_poller();
    }
}

inline void push_global_q(Task* t) {
    t->queue_next = nullptr;
    Lock lock(global_q_mutex);
    if (global_q_tail != nullptr) {
        global_q_tail->queue_next = t;
    } else {
        global_q_head = t;
    }
    global_q_tail = t;
    ++global_q_len;
}

inline void push_global_q_list(Task* head, Task* tail, uint64_t count) {
    if (head == nullptr) {
        return;
    }
    tail->queue_next = nullptr;
    Lock lock(global_q_mutex);
    if (global_q_tail != nullptr) {
        global_q_tail->queue_next = head;
    } else {
        global_q_head = head;
    }
    global_q_tail = tail;
    global_q_len += count;
}

inline bool local_push(Worker* w, Task* t) {
    const uint32_t tail = __atomic_load_n(&w->q_tail, __ATOMIC_RELAXED);
    const uint32_t head = __atomic_load_n(&w->q_head, __ATOMIC_ACQUIRE);
    if (tail - head >= kLocalQueueCap) {
        return false;
    }
    __atomic_store_n(&w->q_ring[tail & kLocalQueueMask], t, __ATOMIC_RELAXED);
    __atomic_store_n(&w->q_tail, tail + 1, __ATOMIC_RELEASE);
    return true;
}

inline Task* local_pop(Worker* w) {
    uint32_t head = __atomic_load_n(&w->q_head, __ATOMIC_RELAXED);
    for (;;) {
        const uint32_t tail = __atomic_load_n(&w->q_tail, __ATOMIC_ACQUIRE);
        if (head == tail) {
            return nullptr;
        }
        Task* t = __atomic_load_n(&w->q_ring[head & kLocalQueueMask], __ATOMIC_RELAXED);
        if (__atomic_compare_exchange_n(&w->q_head, &head, head + 1, false,
                                          __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) {
            return t;
        }
    }
}

Task* steal_from(Worker* self, Worker* victim) {
    uint32_t head = __atomic_load_n(&victim->q_head, __ATOMIC_ACQUIRE);
    for (;;) {
        const uint32_t tail = __atomic_load_n(&victim->q_tail, __ATOMIC_SEQ_CST);
        const int32_t avail = static_cast<int32_t>(tail - head);
        if (avail <= 0) {
            return nullptr;
        }
        uint32_t steal_count = static_cast<uint32_t>(avail) / 2;
        if (steal_count == 0) {
            steal_count = 1;
        }
        if (steal_count > kLocalQueueCap / 2) {
            steal_count = kLocalQueueCap / 2;
        }
        Task* batch[kLocalQueueCap / 2];
        for (uint32_t i = 0; i < steal_count; ++i) {
            batch[i] = __atomic_load_n(&victim->q_ring[(head + i) & kLocalQueueMask], __ATOMIC_RELAXED);
        }
        if (__atomic_compare_exchange_n(&victim->q_head, &head, head + steal_count, false,
                                          __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) {
            Task* first = batch[0];
            for (uint32_t i = 1; i < steal_count; ++i) {
                if (!local_push(self, batch[i])) {
                    push_global_q(batch[i]);
                }
            }
            return first;
        }
    }
}

Task* pop_global_batch(Worker* w) {
    Lock lock(global_q_mutex);
    if (global_q_head == nullptr) {
        return nullptr;
    }
    Task* first = global_q_head;
    global_q_head = first->queue_next;
    first->queue_next = nullptr;
    --global_q_len;
    if (global_q_head == nullptr) {
        global_q_tail = nullptr;
        return first;
    }
    uint64_t take = (target_workers > 1) ? (global_q_len / target_workers) : 31;
    if (take > 31) {
        take = 31;
    }
    while (take > 0 && global_q_head != nullptr) {
        const uint32_t tail = __atomic_load_n(&w->q_tail, __ATOMIC_RELAXED);
        const uint32_t head = __atomic_load_n(&w->q_head, __ATOMIC_ACQUIRE);
        if (tail - head >= kLocalQueueCap) {
            break;
        }
        Task* next = global_q_head;
        global_q_head = next->queue_next;
        next->queue_next = nullptr;
        --global_q_len;
        __atomic_store_n(&w->q_ring[tail & kLocalQueueMask], next, __ATOMIC_RELAXED);
        __atomic_store_n(&w->q_tail, tail + 1, __ATOMIC_RELEASE);
        --take;
    }
    if (global_q_head == nullptr) {
        global_q_tail = nullptr;
    }
    return first;
}

inline void local_push_or_overflow(Worker* w, Task* t) {
    if (local_push(w, t)) {
        return;
    }
    uint32_t head = __atomic_load_n(&w->q_head, __ATOMIC_ACQUIRE);
    for (;;) {
        const uint32_t tail = __atomic_load_n(&w->q_tail, __ATOMIC_RELAXED);
        if (tail - head < kLocalQueueCap) {
            __atomic_store_n(&w->q_ring[tail & kLocalQueueMask], t, __ATOMIC_RELAXED);
            __atomic_store_n(&w->q_tail, tail + 1, __ATOMIC_RELEASE);
            return;
        }
        const uint32_t move = kLocalQueueCap / 2;
        Task* batch[kLocalQueueCap / 2];
        for (uint32_t i = 0; i < move; ++i) {
            batch[i] = __atomic_load_n(&w->q_ring[(head + i) & kLocalQueueMask], __ATOMIC_RELAXED);
        }
        if (__atomic_compare_exchange_n(&w->q_head, &head, head + move, false,
                                          __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) {
            for (uint32_t i = 0; i + 1 < move; ++i) {
                batch[i]->queue_next = batch[i + 1];
            }
            batch[move - 1]->queue_next = t;
            t->queue_next = nullptr;
            push_global_q_list(batch[0], t, move + 1);
            return;
        }
    }
}

void enqueue_task(Task* t) {
    if (t == nullptr) {
        return;
    }
    if (main_pinned_now(t)) {
        __atomic_store_n(&main_ready, t, __ATOMIC_RELEASE);
        wake_main_worker();
        return;
    }
    Worker* w = current_worker();
    if (w != nullptr) {
        local_push_or_overflow(w, t);
    } else {
        push_global_q(t);
    }
    if (target_workers > 1 &&
        (__atomic_load_n(&num_workers_created, __ATOMIC_RELAXED) < target_workers ||
         __atomic_load_n(&idle_count, __ATOMIC_RELAXED) > 0 ||
         __atomic_load_n(&poller_active, __ATOMIC_RELAXED) != 0)) {
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if (__atomic_load_n(&num_workers_created, __ATOMIC_RELAXED) < target_workers ||
            (__atomic_load_n(&spinning_workers, __ATOMIC_SEQ_CST) == 0 &&
             (__atomic_load_n(&idle_count, __ATOMIC_RELAXED) > 0 ||
              (__atomic_load_n(&poller_active, __ATOMIC_RELAXED) != 0 &&
               __atomic_load_n(&poller_wake_pending, __ATOMIC_RELAXED) == 0)))) {
            wake_one_worker();
        }
    }
}

void enqueue_task_list(Task* list) {
    if (list == nullptr) {
        return;
    }
    Task* global_head = nullptr;
    Task* global_tail = nullptr;
    uint64_t global_cnt = 0;
    while (list != nullptr) {
        Task* next = list->queue_next;
        list->queue_next = nullptr;
        if (main_pinned_now(list)) {
            __atomic_store_n(&main_ready, list, __ATOMIC_RELEASE);
            wake_main_worker();
        } else {
            if (global_tail != nullptr) {
                global_tail->queue_next = list;
            } else {
                global_head = list;
            }
            global_tail = list;
            ++global_cnt;
        }
        list = next;
    }
    if (global_head != nullptr) {
        push_global_q_list(global_head, global_tail, global_cnt);
        uint64_t wakes = global_cnt;
        if (wakes > target_workers) {
            wakes = target_workers;
        }
        for (uint64_t i = 0; i < wakes; ++i) {
            wake_one_worker();
        }
    }
}

void park_current(void (*fn)(Task*, void*), void* arg) {
    Worker* w = current_worker();
    Task* t = w->current;
    w->park_task = t;
    w->park_fn = fn;
    w->park_arg = arg;
    // The scheduler's stack has no limit; the scheduler sets t's again
    // before it resumes t.
    set_stack_guard(0);
    ctx_switch(&t->sp, w->sched_sp);
}

inline void finish_park(Worker* w) {
    w->current = nullptr;
    auto fn = w->park_fn;
    if (fn != nullptr) {
        Task* t = w->park_task;
        void* arg = w->park_arg;
#if BAF_SEGMENTED_STACKS
        // Before fn: once it hands t on, t may run elsewhere.
        if (t->seg != nullptr && t->seg->next != nullptr) {
            release_spare_segs(w, t);
        }
#endif
        w->park_fn = nullptr;
        w->park_task = nullptr;
        w->park_arg = nullptr;
        fn(t, arg);
    }
}

// The top of t's stack, where it starts.
inline void* task_stack_top(Task* t) {
#if BAF_SEGMENTED_STACKS
    return reinterpret_cast<void*>(t->first_seg->top);
#else
    return static_cast<uint8_t*>(t->stack) + kTaskMappingBytes;
#endif
}

void free_task_stack(Worker* w, Task* t) {
#if BAF_SEGMENTED_STACKS
    if (t->first_seg != nullptr) {
        release_spare_segs(w, t);
        free_seg(w, t->first_seg);
        t->first_seg = nullptr;
        t->seg = nullptr;
    }
#else
    (void)w;
    if (t->stack != nullptr) {
        baf_sys_munmap(t->stack, kTaskMappingBytes);
    }
#endif
}

void scan_task_frames(Task* t, BafGcMarkCb mark, void* ctx) {
    if (t->env != nullptr) {
        mark(t->env, ctx);
    }
    if (t->scope_state != nullptr) {
        mark(t->scope_state, ctx);
    }
    if (t->locals != nullptr) {
        mark(t->locals, ctx);
    }
    for (BafGcFrame* frame = t->roots; frame != nullptr; frame = frame->prev) {
        for (uint64_t i = 0; i < frame->root_count; ++i) {
            mark(frame->roots[i], ctx);
        }
    }
}

void walk_one_task(BafGcMarkCb mark, void* ctx, void* arg) {
    scan_task_frames(static_cast<Task*>(arg), mark, ctx);
}

// Claims t for scanning, or waits while another thread scans it. Returns false
// once t is scanned for this epoch.
bool claim_task_scan(Task* t, uint64_t epoch) {
    for (;;) {
        uint64_t seen = __atomic_load_n(&t->scan_epoch, __ATOMIC_ACQUIRE);
        if (seen == epoch) {
            return false;
        }
        if (seen == (epoch | kScanBusy)) {
            cpu_pause_sched();
            continue;
        }
        if (__atomic_compare_exchange_n(&t->scan_epoch, &seen, epoch | kScanBusy, false, __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE)) {
            return true;
        }
    }
}

__attribute__((noinline)) void scan_task_before_use(Task* t, uint64_t epoch) {
    // Counted before the claim, so the cycle cannot close in between.
    __atomic_add_fetch(&task_scans_inflight, 1, __ATOMIC_SEQ_CST);
    if (claim_task_scan(t, epoch)) {
        (void)baf_gc_detail::shade_roots(walk_one_task, t);
        __atomic_store_n(&t->scan_epoch, epoch, __ATOMIC_RELEASE);
    }
    __atomic_sub_fetch(&task_scans_inflight, 1, __ATOMIC_SEQ_CST);
}

// Call before t runs, is reused, or is freed. Outside a collection, or once t
// is scanned, this is one comparison.
inline void ensure_task_scanned(Task* t) {
    const uint64_t epoch = __atomic_load_n(&task_scan_epoch, __ATOMIC_RELAXED);
    if (__builtin_expect(__atomic_load_n(&t->scan_epoch, __ATOMIC_RELAXED) != epoch, 0)) {
        scan_task_before_use(t, epoch);
    }
}

void destroy_task(Worker* w, Task* t) {
    ensure_task_scanned(t);
    {
        Lock lock(tasks_mutex);
        if (scan_cursor == t) {
            __atomic_store_n(&scan_cursor, t->all_next, __ATOMIC_RELEASE);
        }
        if (t->all_prev != nullptr) {
            t->all_prev->all_next = t->all_next;
        } else if (all_tasks == t) {
            all_tasks = t->all_next;
        }
        if (t->all_next != nullptr) {
            t->all_next->all_prev = t->all_prev;
        }
        t->all_prev = nullptr;
        t->all_next = nullptr;
    }
    free_task_stack(w, t);
    baf_os_free(t);
}

Task* alloc_task_and_stack(Worker* w) {
    Task* t = nullptr;
    if (w != nullptr && w->local_free_head != nullptr) {
        t = w->local_free_head;
        w->local_free_head = t->queue_next;
        --w->local_free_count;
    } else {
        Task* batch_head = nullptr;
        uint32_t batch_cnt = 0;
        {
            Lock lock(free_tasks_mutex);
            if (global_free_tasks != nullptr) {
                t = global_free_tasks;
                global_free_tasks = t->queue_next;
                --global_free_count;
                if (w != nullptr) {
                    while (batch_cnt + 1 < kTaskCacheBatch && global_free_tasks != nullptr) {
                        Task* next = global_free_tasks;
                        global_free_tasks = next->queue_next;
                        --global_free_count;
                        next->queue_next = batch_head;
                        batch_head = next;
                        ++batch_cnt;
                    }
                }
            }
        }
        if (w != nullptr && batch_head != nullptr) {
            w->local_free_head = batch_head;
            w->local_free_count = batch_cnt;
        }
    }
    if (t != nullptr) {
        // A cached task may still be on the markers' list.
        ensure_task_scanned(t);
        t->queue_next = nullptr;
        t->roots = nullptr;
        t->fn = nullptr;
        t->env = nullptr;
        t->wait_addr = nullptr;
        t->sleep_deadline = 0;
        t->is_main = false;
        t->in_timer_heap = false;
        t->timer_index = 0;
        t->cancel_node = nullptr;
        t->park_state = kParkNone;
        t->wait_pd = nullptr;
        t->wait_is_write = false;
        t->wake_kind = kWakeNone;
        t->poll_prev = nullptr;
        t->poll_next = nullptr;
        t->child_runner = nullptr;
        t->scope_state = nullptr;
        t->child_fn = nullptr;
        t->locals = nullptr;
#if BAF_SEGMENTED_STACKS
        t->seg = t->first_seg;
        t->stack_guard = t->first_seg->guard;
#endif
        return t;
    }

    t = static_cast<Task*>(baf_os_alloc(sizeof(Task)));
    if (t == nullptr) {
        return nullptr;
    }
    *t = Task{};
#if BAF_SEGMENTED_STACKS
    StackSeg* first = alloc_seg(w, kFirstSegShift - kSegMinShift);
    if (first == nullptr) {
        baf_os_free(t);
        return nullptr;
    }
    t->first_seg = first;
    t->seg = first;
    t->stack_guard = first->guard;
    t->stack_bytes = first->size;
#else
    void* stack = map_stack(kTaskMappingBytes, kTaskMappingBytes - kTaskWarmBytes, true);
    if (stack == nullptr) {
        baf_os_free(t);
        return nullptr;
    }
    t->stack = stack;
    t->stack_low = reinterpret_cast<uintptr_t>(stack) + kTaskMappingBytes - kTaskWarmBytes;
#endif
    {
        Lock lock(tasks_mutex);
        t->scan_epoch = __atomic_load_n(&task_scan_epoch, __ATOMIC_RELAXED);
        t->all_prev = nullptr;
        t->all_next = all_tasks;
        if (all_tasks != nullptr) {
            all_tasks->all_prev = t;
        }
        all_tasks = t;
    }
    return t;
}

void recycle_task(Worker* w, Task* t) {
    if (w != nullptr) {
        if (w->local_free_count < kMaxCachedTasksLocal) {
            t->queue_next = w->local_free_head;
            w->local_free_head = t;
            ++w->local_free_count;
            return;
        }
        Task* move_head = w->local_free_head;
        Task* move_tail = move_head;
        uint32_t move_cnt = 1;
        while (move_cnt < kTaskCacheBatch && move_tail->queue_next != nullptr) {
            move_tail = move_tail->queue_next;
            ++move_cnt;
        }
        w->local_free_head = move_tail->queue_next;
        w->local_free_count -= move_cnt;
        move_tail->queue_next = nullptr;

        t->queue_next = w->local_free_head;
        w->local_free_head = t;
        ++w->local_free_count;

        Task* destroy_list = nullptr;
        {
            Lock lock(free_tasks_mutex);
            while (move_head != nullptr) {
                Task* next = move_head->queue_next;
                if (global_free_count < kMaxCachedTasksGlobal) {
                    move_head->queue_next = global_free_tasks;
                    global_free_tasks = move_head;
                    ++global_free_count;
                } else {
                    move_head->queue_next = destroy_list;
                    destroy_list = move_head;
                }
                move_head = next;
            }
        }
        while (destroy_list != nullptr) {
            Task* next = destroy_list->queue_next;
            destroy_task(w, destroy_list);
            destroy_list = next;
        }
        return;
    }
    {
        Lock lock(free_tasks_mutex);
        if (global_free_count < kMaxCachedTasksGlobal) {
            t->queue_next = global_free_tasks;
            global_free_tasks = t;
            ++global_free_count;
            return;
        }
    }
    destroy_task(w, t);
}

void task_exit_cb(Task* t, void*) {
    Worker* w = current_worker();
    if (w != nullptr) {
        __atomic_store_n(&w->live_delta, w->live_delta - 1, __ATOMIC_RELEASE);
    }

    Task* wake_drain = nullptr;
    if (__builtin_expect(__atomic_load_n(&drain_active, __ATOMIC_ACQUIRE) != 0, 0)) {
        Lock lock(drain_mutex);
        if (total_live_tasks() <= 1 && drain_waiter != nullptr) {
            wake_drain = drain_waiter;
            drain_waiter = nullptr;
        }
    }

    recycle_task(w, t);

    if (wake_drain != nullptr) {
        enqueue_task(wake_drain);
    }
}

// Stack overflow reporting.
//
// A task that recurses past its stack runs into the guard page and faults.
// SIGSEGV is handled on a per-thread alternate stack: a fault in the guard
// page of the running task's stack, or just below the main thread's stack,
// prints a panic. Any other fault restores the default action and returns,
// so the instruction faults again and the process dies as it did before.

constexpr uint64_t kSigSegv = 11;
constexpr uint64_t kSigBus = 7;
constexpr uint64_t kSaSiginfo = 4;
constexpr uint64_t kSaOnstack = 0x08000000;
constexpr uint64_t kSaRestorer = 0x04000000;
constexpr uint64_t kSigDfl = 0;
// How far from the main stack's estimated rlimit bound a fault still counts
// as an overflow. The estimate is low by however much of the stack was in use
// at startup (arguments, environment, startup frames).
constexpr uint64_t kMainOverflowSlack = 1024 * 1024;

struct KernelSigaction {
    uint64_t handler;
    uint64_t flags;
    uint64_t restorer;
    uint64_t mask;
};

struct KernelStack {
    void* sp;
    int32_t flags;
    uint64_t size;
};

struct KernelRlimit {
    uint64_t cur;
    uint64_t max;
};

// Lowest address the main thread's stack may grow to, or 0 if unbounded.
uintptr_t main_stack_low = 0;

extern "C" void baf_overflow_restorer();

#if defined(__x86_64__)
asm(".text\n"
    ".p2align 4\n"
    "baf_overflow_restorer:\n"
    "    mov $15, %rax\n"
    "    syscall\n"
    "    ud2\n");
#elif defined(__aarch64__)
asm(".text\n"
    ".p2align 2\n"
    "baf_overflow_restorer:\n"
    "    mov x8, #139\n"
    "    svc #0\n"
    "    brk #0\n");
#endif

void write_overflow(const char* msg) {
    int64_t len = 0;
    while (msg[len] != '\0') {
        ++len;
    }
    (void)baf_sys_write(2, msg, len);
}

bool is_known_worker(Worker* w) {
    if (w == &main_worker) {
        return true;
    }
    const uint32_t n = __atomic_load_n(&worker_vec_len, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < n; ++i) {
        if (__atomic_load_n(&worker_vec[i], __ATOMIC_ACQUIRE) == w) {
            return true;
        }
    }
    return false;
}

// Opens the stack of the running task t down past addr. Returns false if
// the kernel refused.
bool grow_stack(Task* t, uintptr_t addr) {
    const uintptr_t floor = reinterpret_cast<uintptr_t>(t->stack) + kGuardBytes;
    uintptr_t low = addr & ~uintptr_t(kGuardBytes - 1);
    low = low - floor > kTaskGrowBytes ? low - kTaskGrowBytes : floor;
    if (syscall(SYS_mprotect, low, t->stack_low - low, PROT_READ | PROT_WRITE) != 0) {
        return false;
    }
    t->stack_low = low;
    return true;
}

// Set once baf_task_init has made the main thread's thread pointer a Worker.
bool tasks_started = false;

// Whether a fault at addr lies at the bound the main thread's stack may grow to.
bool is_main_overflow(uintptr_t addr) {
    return main_stack_low != 0 && addr < main_stack_low + kMainOverflowSlack &&
           addr + kMainOverflowSlack >= main_stack_low;
}

// Gives the main thread an alternate signal stack once for the life of the
// process, since the runtime may be initialized again after a shutdown.
void install_main_sig_stack() {
    static void* main_sig_stack = nullptr;
    if (main_sig_stack != nullptr) {
        return;
    }
    void* mem = map_stack(kSigMappingBytes, kGuardBytes);
    if (mem == nullptr) {
        baf_gc_detail::panic_gc("panic: out of memory allocating signal stack", 0, false);
    }
    KernelStack ss{};
    ss.sp = static_cast<uint8_t*>(mem) + kGuardBytes;
    ss.flags = 0;
    ss.size = kSigStackBytes;
    const int64_t rc = syscall(SYS_sigaltstack, reinterpret_cast<uint64_t>(&ss), 0);
    if (rc != 0) {
        baf_gc_detail::panic_gc("panic: could not set signal stack, Linux errno ", -rc, true);
    }
    main_sig_stack = mem;
}

// Prints the trace of the code that faulted, from the registers it had.
void trace_fault(void* ucontext) {
    const auto* uc = static_cast<const uint8_t*>(ucontext);
#if defined(__x86_64__)
    // uc_mcontext.gregs follows uc_flags, uc_link and uc_stack; REG_RBP is 10, REG_RIP 16.
    const auto* gregs = reinterpret_cast<const uint64_t*>(uc + 40);
    baf_trace_detail::print_trace_from(gregs[16], gregs[10]);
#elif defined(__aarch64__)
    // uc_mcontext (struct sigcontext) is at 176: fault_address, regs[31], sp, pc.
    const auto* regs = reinterpret_cast<const uint64_t*>(uc + 176 + 8);
    baf_trace_detail::print_trace_from(regs[32], regs[29]);
#endif
}

// Runs on the alternate signal stack, which the interrupted code's stack
// limit does not describe: it clears the limit before calling anything.
BAF_NO_SPLIT_STACK void overflow_handler(int sig, void* info, void* ucontext) {
    set_stack_guard(0);
    // si_addr follows si_signo, si_errno, si_code and padding on 64-bit Linux.
    const uintptr_t addr = *reinterpret_cast<uintptr_t*>(static_cast<uint8_t*>(info) + 16);
    // Only threads that run tasks set an alternate stack; on any other
    // thread the thread pointer is not a Worker.
    Worker* w = current_worker();
    Task* t = (w != nullptr && is_known_worker(w)) ? w->current : nullptr;
    // Before baf_task_init, and in programs that never spawn, only the main
    // thread runs Baf code and the thread pointer is not a Worker yet.
    const bool main_before_tasks = t == nullptr && !__atomic_load_n(&tasks_started, __ATOMIC_ACQUIRE);
    if (main_before_tasks && sig == static_cast<int>(kSigSegv) && is_main_overflow(addr)) {
        write_overflow("panic: stack overflow in main (limit set by ulimit -s)\n");
        trace_fault(ucontext);
        baf_sys_exit(1);
    }
    if (t != nullptr && sig == static_cast<int>(kSigSegv)) {
        if (BAF_SEGMENTED_STACKS && !t->is_main) {
            // Segments have no guard pages; this fault is not an overflow.
        } else if (!t->is_main && t->stack != nullptr) {
            const uintptr_t base = reinterpret_cast<uintptr_t>(t->stack);
            if (addr >= base && addr < base + kGuardBytes) {
                write_overflow("panic: stack overflow (task stack limit is 64 MiB)\n");
                trace_fault(ucontext);
                baf_sys_exit(1);
            }
            if (addr >= base + kGuardBytes && addr < t->stack_low) {
                if (grow_stack(t, addr)) {
                    return;
                }
                write_overflow("panic: out of memory growing task stack\n");
                baf_sys_exit(1);
            }
        } else if (t->is_main && is_main_overflow(addr)) {
            write_overflow("panic: stack overflow in main (limit set by ulimit -s)\n");
            trace_fault(ucontext);
            baf_sys_exit(1);
        }
    }
    // Not ours: restore the default action and return, so the instruction
    // faults again and the process dies as it would have without a handler.
    KernelSigaction dfl{};
    dfl.handler = kSigDfl;
    (void)syscall(SYS_rt_sigaction, static_cast<uint64_t>(sig), reinterpret_cast<uint64_t>(&dfl), 0,
                  sizeof(uint64_t));
}

// Gives the calling thread an alternate signal stack, so the overflow handler
// can run when the thread's own stack is exhausted.
// Task stacks cannot grow without it.
void install_sig_stack(Worker* w) {
    void* mem = map_stack(kSigMappingBytes, kGuardBytes);
    if (mem == nullptr) {
        baf_gc_detail::panic_gc("panic: out of memory allocating signal stack", 0, false);
    }
    KernelStack ss{};
    ss.sp = static_cast<uint8_t*>(mem) + kGuardBytes;
    ss.flags = 0;
    ss.size = kSigStackBytes;
    const int64_t rc = syscall(SYS_sigaltstack, reinterpret_cast<uint64_t>(&ss), 0);
    if (rc != 0) {
        baf_gc_detail::panic_gc("panic: could not set signal stack, Linux errno ", -rc, true);
    }
    w->sig_stack = mem;
}

void install_overflow_handler() {
    KernelRlimit lim{};
    if (syscall(SYS_prlimit64, 0, 3 /* RLIMIT_STACK */, 0, reinterpret_cast<uint64_t>(&lim)) == 0 &&
        lim.cur != ~uint64_t(0)) {
        uint8_t here = 0;
        const uintptr_t sp = reinterpret_cast<uintptr_t>(&here);
        // The stack's top lies above sp, so this bound is a little low.
        if (lim.cur < sp) {
            main_stack_low = sp - lim.cur;
        }
    }
    KernelSigaction act{};
    act.handler = reinterpret_cast<uint64_t>(&overflow_handler);
    act.flags = kSaSiginfo | kSaOnstack | kSaRestorer;
    act.restorer = reinterpret_cast<uint64_t>(&baf_overflow_restorer);
    act.mask = 0;
    (void)syscall(SYS_rt_sigaction, kSigSegv, reinterpret_cast<uint64_t>(&act), 0, sizeof(uint64_t));
    (void)syscall(SYS_rt_sigaction, kSigBus, reinterpret_cast<uint64_t>(&act), 0, sizeof(uint64_t));
}

// Gives the pages a finished task grew back to the kernel and closes them
// again. Runs on that stack, whose live frames all sit in the warm region.
#if !BAF_SEGMENTED_STACKS
void release_grown_stack(Task* t) {
    const uintptr_t warm = reinterpret_cast<uintptr_t>(t->stack) + kTaskMappingBytes - kTaskWarmBytes;
    if (t->stack_low >= warm) {
        return;
    }
    const uint64_t len = warm - t->stack_low;
    (void)syscall(SYS_madvise, t->stack_low, len, MADV_DONTNEED);
    if (syscall(SYS_mprotect, t->stack_low, len, PROT_NONE) == 0) {
        t->stack_low = warm;
    }
}
#endif

[[noreturn]] void task_entry() {
    Task* t = current_worker()->current;
    if (t->child_runner != nullptr) {
        t->child_runner(t->scope_state, t->child_fn, t->env);
    } else {
        t->fn(t->env);
    }
#if !BAF_SEGMENTED_STACKS
    release_grown_stack(t);
#endif
    t->child_runner = nullptr;
    t->scope_state = nullptr;
    t->child_fn = nullptr;
    t->env = nullptr;
    t->roots = nullptr;
    t->locals = nullptr;
    __atomic_store_n(&t->cancel_node, nullptr, __ATOMIC_RELEASE);
    park_current(task_exit_cb, nullptr);
    __builtin_trap();
}

void worker0_sched_entry() {
    Worker* w = current_worker();
    finish_park(w);
    worker_sched_loop(w);
}

void worker_thread_entry() {
    Worker* w = current_worker();
    install_sig_stack(w);
    __atomic_store_n(&w->state, kWorkerRunning, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&stop_requested_flag, __ATOMIC_SEQ_CST) != 0) {
        park_worker_for_gc(w);
    }
    worker_sched_loop(w);
    flush_seg_cache(w);

    __atomic_store_n(&w->state, kWorkerBlocked, __ATOMIC_SEQ_CST);
    notify_world();
    {
        Lock lock(world_mutex);
        baf_gc_detail::flush_thread_cache(&w->gc_cache_storage);
    }
    exit_thread();
}

// --- Timer Min-Heap ---

void timer_swap(uint32_t i, uint32_t j) {
    Task* a = timer_heap[i];
    Task* b = timer_heap[j];
    timer_heap[i] = b;
    timer_heap[j] = a;
    b->timer_index = i;
    a->timer_index = j;
}

void timer_sift_up(uint32_t idx) {
    while (idx > 0) {
        const uint32_t parent = (idx - 1) / 2;
        if (timer_heap[idx]->sleep_deadline >= timer_heap[parent]->sleep_deadline) {
            break;
        }
        timer_swap(idx, parent);
        idx = parent;
    }
}

void timer_sift_down(uint32_t idx) {
    for (;;) {
        const uint32_t left = idx * 2 + 1;
        const uint32_t right = left + 1;
        uint32_t smallest = idx;
        if (left < timer_len && timer_heap[left]->sleep_deadline < timer_heap[smallest]->sleep_deadline) {
            smallest = left;
        }
        if (right < timer_len && timer_heap[right]->sleep_deadline < timer_heap[smallest]->sleep_deadline) {
            smallest = right;
        }
        if (smallest == idx) {
            break;
        }
        timer_swap(idx, smallest);
        idx = smallest;
    }
}

void timer_push_locked(Task* t) {
    if (timer_len == timer_cap) {
        const uint32_t new_cap = (timer_cap == 0) ? 256 : (timer_cap * 2);
        auto* next_heap = static_cast<Task**>(baf_sys_mmap(new_cap * sizeof(Task*)));
        if (next_heap == nullptr) {
            baf_gc_detail::panic_gc("panic: out of memory growing timer heap", 0, false);
        }
        if (timer_heap != nullptr) {
            baf_rt_memcpy(next_heap, timer_heap, timer_len * sizeof(Task*));
            baf_sys_munmap(timer_heap, timer_cap * sizeof(Task*));
        }
        timer_heap = next_heap;
        timer_cap = new_cap;
    }
    t->in_timer_heap = true;
    t->timer_index = timer_len;
    timer_heap[timer_len] = t;
    __atomic_store_n(&timer_len, timer_len + 1, __ATOMIC_RELEASE);
    timer_sift_up(t->timer_index);
}

void timer_remove_locked(uint32_t idx) {
    if (idx >= timer_len) {
        return;
    }
    Task* removed = timer_heap[idx];
    removed->in_timer_heap = false;
    removed->timer_index = 0;
    const uint32_t new_len = timer_len - 1;
    __atomic_store_n(&timer_len, new_len, __ATOMIC_RELEASE);
    if (idx < new_len) {
        Task* moved = timer_heap[new_len];
        timer_heap[idx] = moved;
        moved->timer_index = idx;
        timer_sift_up(idx);
        if (moved->timer_index == idx) {
            timer_sift_down(idx);
        }
    }
}

bool claim_cancellable_wake(Task* t) {
    int32_t s = __atomic_load_n(&t->park_state, __ATOMIC_SEQ_CST);
    for (;;) {
        if (s == kParkRegistering) {
            if (__atomic_compare_exchange_n(&t->park_state, &s, kParkWokenDuringReg, false,
                                            __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
                return false;
            }
        } else if (s == kParkWaiting) {
            if (__atomic_compare_exchange_n(&t->park_state, &s, kParkWoken, false,
                                            __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
                return true;
            }
        } else {
            return false;
        }
    }
}

void cancel_subtree_locked(CancelNode* node, int32_t reason) {
    Lock lock(node->mutex);
    if (__atomic_load_n(&node->state, __ATOMIC_RELAXED) == BAF_CANCEL_NONE) {
        __atomic_store_n(&node->state, reason, __ATOMIC_SEQ_CST);
    }
    for (CancelNode* child = node->first_child; child != nullptr; child = child->next_sibling) {
        cancel_subtree_locked(child, reason);
    }
}

void cancel_node_trigger(CancelNode* root, int32_t reason) {
    if (root == nullptr) {
        return;
    }
    cancel_subtree_locked(root, reason);
    Task* to_wake = nullptr;
    {
        Lock lock(tasks_mutex);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        for (Task* t = all_tasks; t != nullptr; t = t->all_next) {
            CancelNode* cn = __atomic_load_n(&t->cancel_node, __ATOMIC_ACQUIRE);
            if (cn != nullptr && __atomic_load_n(&cn->state, __ATOMIC_ACQUIRE) != BAF_CANCEL_NONE) {
                if (claim_cancellable_wake(t)) {
                    t->wake_kind = kWakeOther;
                    t->queue_next = to_wake;
                    to_wake = t;
                }
            }
        }
    }
    if (to_wake != nullptr) {
        enqueue_task_list(to_wake);
    }
}

[[gnu::noinline, gnu::cold]] int32_t cancel_node_check_deadline_slow(CancelNode* node) {
    if (monotonic_ns() >= node->deadline_ns) {
        cancel_node_trigger(node, BAF_CANCEL_DEADLINE);
        return __atomic_load_n(&node->state, __ATOMIC_ACQUIRE);
    }
    return BAF_CANCEL_NONE;
}

inline int32_t cancel_node_check_reason(CancelNode* node) {
    if (node == nullptr) {
        return BAF_CANCEL_NONE;
    }
    const int32_t s = __atomic_load_n(&node->state, __ATOMIC_ACQUIRE);
    if (__builtin_expect(s != BAF_CANCEL_NONE, 0)) {
        return s;
    }
    if (__builtin_expect(node->deadline_ns != 0, 0)) {
        return cancel_node_check_deadline_slow(node);
    }
    return BAF_CANCEL_NONE;
}

int64_t poll_expired_timers(Task*& ready_head) {
    const int64_t now = monotonic_ns();
    Lock lock(timer_mutex);
    while (timer_len > 0 && timer_heap[0]->sleep_deadline <= now) {
        Task* t = timer_heap[0];
        t->in_timer_heap = false;
        t->timer_index = 0;
        const uint32_t new_len = timer_len - 1;
        __atomic_store_n(&timer_len, new_len, __ATOMIC_RELEASE);
        if (new_len > 0) {
            timer_heap[0] = timer_heap[new_len];
            timer_heap[0]->timer_index = 0;
            timer_sift_down(0);
        }
        if (claim_cancellable_wake(t)) {
            t->wake_kind = kWakeOther;
            t->queue_next = ready_head;
            ready_head = t;
        }
    }
    if (timer_len == 0) {
        return -1;
    }
    const int64_t rem = timer_heap[0]->sleep_deadline - now;
    return rem > 0 ? rem : 0;
}

struct CancellableWaitArgs {
    PollDesc* pd;
    bool is_write;
    int64_t deadline_ns; // 0 = no deadline
    CancelNode* cancel;
};

void park_cancellable_cb(Task* t, void* raw_arg) {
    const auto* args = static_cast<const CancellableWaitArgs*>(raw_arg);
    bool wake_now = false;
    if (args->cancel != nullptr) {
        // Order the caller's kParkRegistering store (and prior cancel_node publication)
        // before reading cancel->state, pairing with cancel_node_trigger().
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        wake_now = (__atomic_load_n(&args->cancel->state, __ATOMIC_ACQUIRE) != BAF_CANCEL_NONE);
    }

    if (!wake_now && args->pd != nullptr) {
        Lock lock(args->pd->mutex);
        if (args->pd->closing) {
            wake_now = true;
        } else if (!args->is_write) {
            if (__atomic_load_n(&args->pd->read_ready, __ATOMIC_RELAXED) != 0) {
                __atomic_store_n(&args->pd->read_ready, 0, __ATOMIC_RELEASE);
                wake_now = true;
            } else {
                auto* head = static_cast<Task*>(args->pd->read_waiters);
                t->poll_prev = nullptr;
                t->poll_next = head;
                if (head != nullptr) {
                    head->poll_prev = t;
                }
                args->pd->read_waiters = t;
                t->wait_pd = args->pd;
                t->wait_is_write = false;
            }
        } else {
            if (__atomic_load_n(&args->pd->write_ready, __ATOMIC_RELAXED) != 0) {
                __atomic_store_n(&args->pd->write_ready, 0, __ATOMIC_RELEASE);
                wake_now = true;
            } else {
                auto* head = static_cast<Task*>(args->pd->write_waiters);
                t->poll_prev = nullptr;
                t->poll_next = head;
                if (head != nullptr) {
                    head->poll_prev = t;
                }
                args->pd->write_waiters = t;
                t->wait_pd = args->pd;
                t->wait_is_write = true;
            }
        }
    }

    if (!wake_now && args->deadline_ns > 0) {
        if (monotonic_ns() >= args->deadline_ns) {
            wake_now = true;
        } else {
            t->sleep_deadline = args->deadline_ns;
            bool is_earliest = false;
            {
                Lock lock(timer_mutex);
                timer_push_locked(t);
                is_earliest = (t->timer_index == 0);
            }
            if (is_earliest && __atomic_load_n(&poller_active, __ATOMIC_SEQ_CST) != 0) {
                wake_poller();
            }
        }
    }

    if (wake_now) {
        t->wake_kind = kWakeOther;
        __atomic_store_n(&t->park_state, kParkWoken, __ATOMIC_RELEASE);
        enqueue_task(t);
        return;
    }

    int32_t expected = kParkRegistering;
    if (!__atomic_compare_exchange_n(&t->park_state, &expected, kParkWaiting, false,
                                     __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
        t->wake_kind = kWakeOther;
        __atomic_store_n(&t->park_state, kParkWoken, __ATOMIC_RELEASE);
        enqueue_task(t);
    }
    // Nothing may access args, cancel, or t once kParkWaiting is published.
}

[[gnu::noinline, gnu::cold]] void cleanup_cancellable_park_slow(Task* t, const CancellableWaitArgs& args) {
    if (args.pd != nullptr && t->wake_kind != kWakePoll) {
        Lock lock(args.pd->mutex);
        if (t->wait_pd == args.pd) {
            void** head_ptr = t->wait_is_write ? &args.pd->write_waiters : &args.pd->read_waiters;
            if (t->poll_prev != nullptr) {
                t->poll_prev->poll_next = t->poll_next;
            } else if (*head_ptr == t) {
                *head_ptr = t->poll_next;
            }
            if (t->poll_next != nullptr) {
                t->poll_next->poll_prev = t->poll_prev;
            }
            t->poll_prev = nullptr;
            t->poll_next = nullptr;
            t->wait_pd = nullptr;
        }
    }

    if (args.deadline_ns > 0) {
        Lock lock(timer_mutex);
        if (t->in_timer_heap) {
            timer_remove_locked(t->timer_index);
        }
    }

    t->wake_kind = kWakeNone;
    __atomic_store_n(&t->park_state, kParkNone, __ATOMIC_RELEASE);
}

inline void cleanup_cancellable_park(Task* t, const CancellableWaitArgs& args) {
    if (__builtin_expect(t->wake_kind == kWakePoll && args.deadline_ns == 0, 1)) {
        t->wake_kind = kWakeNone;
        __atomic_store_n(&t->park_state, kParkNone, __ATOMIC_RELEASE);
        return;
    }
    cleanup_cancellable_park_slow(t, args);
}

// --- Netpoller ---

void netpoll_ready(PollDesc* pd, uint32_t events, Task*& ready_head) {
    Task* to_wake = nullptr;
    const bool is_err = (events & (EPOLLERR | EPOLLHUP | EPOLLRDHUP)) != 0;
    const bool can_read = (events & EPOLLIN) != 0 || is_err;
    const bool can_write = (events & EPOLLOUT) != 0 || is_err;

    {
        Lock lock(pd->mutex);
        if (can_read) {
            bool woke_read = false;
            if (pd->read_waiters != nullptr) {
                auto* head = static_cast<Task*>(pd->read_waiters);
                pd->read_waiters = nullptr;
                while (head != nullptr) {
                    Task* next = head->poll_next;
                    head->poll_prev = nullptr;
                    head->poll_next = nullptr;
                    head->wait_pd = nullptr;
                    if (claim_cancellable_wake(head)) {
                        woke_read = true;
                        head->wake_kind = kWakePoll;
                        head->queue_next = to_wake;
                        to_wake = head;
                    }
                    head = next;
                }
            }
            if (!woke_read) {
                __atomic_store_n(&pd->read_ready, 1, __ATOMIC_RELEASE);
            }
        }
        if (can_write) {
            bool woke_write = false;
            if (pd->write_waiters != nullptr) {
                auto* head = static_cast<Task*>(pd->write_waiters);
                pd->write_waiters = nullptr;
                while (head != nullptr) {
                    Task* next = head->poll_next;
                    head->poll_prev = nullptr;
                    head->poll_next = nullptr;
                    head->wait_pd = nullptr;
                    if (claim_cancellable_wake(head)) {
                        woke_write = true;
                        head->wake_kind = kWakePoll;
                        head->queue_next = to_wake;
                        to_wake = head;
                    }
                    head = next;
                }
            }
            if (!woke_write) {
                __atomic_store_n(&pd->write_ready, 1, __ATOMIC_RELEASE);
            }
        }
    }

    while (to_wake != nullptr) {
        Task* next = to_wake->queue_next;
        to_wake->queue_next = ready_head;
        ready_head = to_wake;
        to_wake = next;
    }
}

// --- Scheduler Polling & Idle ---

bool any_stealable_work(Worker* self) {
    const uint32_t nworkers = __atomic_load_n(&worker_vec_len, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < nworkers; ++i) {
        Worker* peer = worker_vec[i];
        if (peer == nullptr || peer == self) {
            continue;
        }
        const uint32_t h = __atomic_load_n(&peer->q_head, __ATOMIC_ACQUIRE);
        const uint32_t t = __atomic_load_n(&peer->q_tail, __ATOMIC_ACQUIRE);
        if (t != h) {
            return true;
        }
    }
    return false;
}

inline bool has_poll_sources() {
    return __atomic_load_n(&netpoll_open_count, __ATOMIC_ACQUIRE) > 0 ||
           __atomic_load_n(&timer_len, __ATOMIC_ACQUIRE) > 0;
}

Task* dispatch_ready_list(Worker* w, Task* ready_list) {
    uint64_t total = 0;
    for (Task* cur = ready_list; cur != nullptr; cur = cur->queue_next) {
        if (!main_pinned_now(cur)) {
            ++total;
        }
    }
    uint64_t local_quota = kLocalQueueCap;
    if (target_workers > 1) {
        local_quota = total / target_workers;
        if (local_quota > 16) {
            local_quota = 16;
        }
    }

    Task* direct = nullptr;
    Task* global_head = nullptr;
    Task* global_tail = nullptr;
    uint64_t local_pushed = 0;
    uint64_t global_cnt = 0;

    while (ready_list != nullptr) {
        Task* t = ready_list;
        ready_list = t->queue_next;
        t->queue_next = nullptr;
        if (main_pinned_now(t)) {
            if (w->is_main_worker && direct == nullptr) {
                direct = t;
            } else {
                __atomic_store_n(&main_ready, t, __ATOMIC_RELEASE);
                wake_main_worker();
            }
            continue;
        }
        if (direct == nullptr) {
            direct = t;
            continue;
        }
        if (local_pushed < local_quota && local_push(w, t)) {
            ++local_pushed;
            continue;
        }
        if (global_tail != nullptr) {
            global_tail->queue_next = t;
        } else {
            global_head = t;
        }
        global_tail = t;
        ++global_cnt;
    }

    if (global_head != nullptr) {
        push_global_q_list(global_head, global_tail, global_cnt);
    }
    const uint64_t extra = local_pushed + global_cnt;
    if (extra > 0 && target_workers > 1) {
        uint64_t wakes = extra;
        if (wakes >= target_workers) {
            wakes = target_workers - 1;
        }
        wake_idle_workers(wakes);
    }
    return direct;
}

Task* poll_net_and_timers_raw(Worker* w, bool blocking) {
    struct epoll_event events[kEpollBatch];
    Task* ready_list = nullptr;
    const int64_t timeout_ns = poll_expired_timers(ready_list);
    if (ready_list != nullptr) {
        return ready_list;
    }

    int64_t n = 0;
    if (!blocking) {
        n = syscall(SYS_epoll_pwait, static_cast<uint64_t>(epfd),
                    reinterpret_cast<uint64_t>(events), kEpollBatch, 0, 0, 0);
    } else {
        enter_worker_blocked(w);
        for (;;) {
            if (timeout_ns >= 0) {
                struct timespec ts{};
                ts.tv_sec = timeout_ns / 1000000000LL;
                ts.tv_nsec = timeout_ns % 1000000000LL;
                n = syscall(SYS_epoll_pwait2, static_cast<uint64_t>(epfd),
                            reinterpret_cast<uint64_t>(events), kEpollBatch,
                            reinterpret_cast<uint64_t>(&ts), 0, 8);
                if (n == -ENOSYS) {
                    int64_t ms = (timeout_ns + 999999LL) / 1000000LL;
                    if (timeout_ns > 0 && ms == 0) {
                        ms = 1;
                    }
                    n = syscall(SYS_epoll_pwait, static_cast<uint64_t>(epfd),
                                reinterpret_cast<uint64_t>(events), kEpollBatch,
                                static_cast<uint64_t>(ms), 0, 0);
                }
            } else {
                n = syscall(SYS_epoll_pwait, static_cast<uint64_t>(epfd),
                            reinterpret_cast<uint64_t>(events), kEpollBatch,
                            static_cast<uint64_t>(-1), 0, 0);
            }
            if (n == -EINTR) {
                if (__atomic_load_n(&stop_requested_flag, __ATOMIC_ACQUIRE) != 0) {
                    leave_worker_blocked(w);
                    if (__atomic_load_n(&shutting_down, __ATOMIC_ACQUIRE)) {
                        return nullptr;
                    }
                    enter_worker_blocked(w);
                    continue;
                }
                continue;
            }
            break;
        }
        leave_worker_blocked(w);
    }

    for (int64_t i = 0; i < n; ++i) {
        if (events[i].data.u64 == 0) {
            drain_wake_efd();
        } else {
            auto* pd = reinterpret_cast<PollDesc*>(events[i].data.ptr);
            netpoll_ready(pd, events[i].events, ready_list);
        }
    }
    (void)poll_expired_timers(ready_list);
    return ready_list;
}

Task* worker_go_idle(Worker* w) {
    for (;;) {
        if (__atomic_load_n(&stop_requested_flag, __ATOMIC_ACQUIRE) != 0) {
            park_worker_for_gc(w);
        }
        if (__atomic_load_n(&shutting_down, __ATOMIC_ACQUIRE)) {
            return nullptr;
        }
        if (__builtin_expect(__atomic_load_n(&drain_active, __ATOMIC_SEQ_CST) != 0, 0)) {
            Task* wake_drain = nullptr;
            {
                Lock lock(drain_mutex);
                if (total_live_tasks() <= 1 && drain_waiter != nullptr) {
                    wake_drain = drain_waiter;
                    drain_waiter = nullptr;
                }
            }
            if (wake_drain != nullptr) {
                enqueue_task(wake_drain);
            }
        }
        int32_t zero = 0;
        if (__atomic_compare_exchange_n(&poller_active, &zero, 1, false,
                                          __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) {
            __atomic_store_n(&poller_handoff, 0, __ATOMIC_RELAXED);
            __atomic_store_n(&poller_worker, w, __ATOMIC_SEQ_CST);
            // Dekker re-check after publishing poller_active/poller_worker.
            if (__atomic_load_n(&shutting_down, __ATOMIC_ACQUIRE) ||
                __atomic_load_n(&stop_requested_flag, __ATOMIC_SEQ_CST) != 0 ||
                (w->is_main_worker && __atomic_load_n(&main_ready, __ATOMIC_ACQUIRE) != nullptr) ||
                __atomic_load_n(&global_q_len, __ATOMIC_ACQUIRE) > 0 ||
                any_stealable_work(w)) {
                __atomic_store_n(&poller_worker, nullptr, __ATOMIC_RELEASE);
                __atomic_store_n(&poller_active, 0, __ATOMIC_RELEASE);
                return nullptr;
            }
            Task* ready = poll_net_and_timers_raw(w, true);
            __atomic_store_n(&poller_worker, nullptr, __ATOMIC_RELEASE);
            __atomic_store_n(&poller_active, 0, __ATOMIC_RELEASE);
            if (ready != nullptr) {
                if (Task* direct = dispatch_ready_list(w, ready)) {
                    return direct;
                }
            }
            continue;
        }

        // Another worker is already polling epoll; park on our futex.
        {
            Lock lock(idle_mutex);
            if (__atomic_load_n(&shutting_down, __ATOMIC_ACQUIRE) ||
                __atomic_load_n(&stop_requested_flag, __ATOMIC_SEQ_CST) != 0 ||
                (w->is_main_worker && __atomic_load_n(&main_ready, __ATOMIC_ACQUIRE) != nullptr) ||
                __atomic_load_n(&global_q_len, __ATOMIC_ACQUIRE) > 0) {
                return nullptr;
            }
            if (__atomic_load_n(&poller_active, __ATOMIC_SEQ_CST) == 0) {
                continue;
            }
            __atomic_store_n(&w->parked, 1, __ATOMIC_RELAXED);
            w->idle_next = idle_head;
            w->in_idle_list = true;
            idle_head = w;
            __atomic_add_fetch(&idle_count, 1, __ATOMIC_SEQ_CST);
        }

        if (any_stealable_work(w)) {
            bool removed = false;
            {
                Lock lock(idle_mutex);
                if (w->in_idle_list) {
                    Worker** link = &idle_head;
                    while (*link != nullptr) {
                        if (*link == w) {
                            *link = w->idle_next;
                            w->idle_next = nullptr;
                            w->in_idle_list = false;
                            __atomic_sub_fetch(&idle_count, 1, __ATOMIC_SEQ_CST);
                            __atomic_store_n(&w->parked, 0, __ATOMIC_RELEASE);
                            removed = true;
                            break;
                        }
                        link = &(*link)->idle_next;
                    }
                }
            }
            if (removed) {
                return nullptr;
            }
        }

        enter_worker_blocked(w);
        while (__atomic_load_n(&w->parked, __ATOMIC_ACQUIRE) != 0) {
            futex_wait(&w->parked, 1);
        }
        leave_worker_blocked(w);
        return nullptr;
    }
}

inline uint32_t next_rand(Worker* w) {
    uint32_t x = w->rng_state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    w->rng_state = x;
    return x;
}

// Tasks and memory reclamation can occupy a worker for a long time. Before
// starting either, leave an idle worker waiting on timers and network events.
inline void hand_off_poller() {
    if (__atomic_load_n(&poller_handoff, __ATOMIC_RELAXED) != 0) {
        __atomic_store_n(&poller_handoff, 0, __ATOMIC_RELAXED);
    }
    if (__atomic_load_n(&poller_active, __ATOMIC_SEQ_CST) != 0 || !has_poll_sources() ||
        __atomic_load_n(&spinning_workers, __ATOMIC_SEQ_CST) > 0 ||
        (__atomic_load_n(&idle_count, __ATOMIC_SEQ_CST) <= 0 &&
         __atomic_load_n(&num_workers_created, __ATOMIC_RELAXED) >= target_workers)) {
        return;
    }
    if (__atomic_exchange_n(&poller_handoff, 1, __ATOMIC_ACQ_REL) == 0) {
        wake_one_worker();
    }
}

// Reclaim one batch so the caller can look for tasks again. Unmapping can wait
// milliseconds on the kernel, so only one worker does this at a time.
bool reclaim_while_idle() {
    if (!baf_gc_detail::has_retired_mappings() && !baf_gc_detail::has_pending_sweep()) {
        return false;
    }
    if (__atomic_exchange_n(&idle_reclaimer_active, 1, __ATOMIC_ACQUIRE) != 0) {
        return false;
    }
    hand_off_poller();
    const bool reclaimed = baf_gc_detail::release_retired_mappings() || baf_gc_detail::assist_sweep();
    __atomic_store_n(&idle_reclaimer_active, 0, __ATOMIC_RELEASE);
    return reclaimed;
}

Task* find_runnable_task(Worker* w) {
    for (;;) {
        if (__atomic_load_n(&stop_requested_flag, __ATOMIC_ACQUIRE) != 0) {
            park_worker_for_gc(w);
        }
        if (__atomic_load_n(&shutting_down, __ATOMIC_ACQUIRE)) {
            if (!w->is_main_worker) {
                return nullptr;
            }
        }

        if (w->is_main_worker) {
            Task* m = __atomic_exchange_n(&main_ready, nullptr, __ATOMIC_ACQ_REL);
            if (m != nullptr) {
                return m;
            }
            if (w->deferred_main != nullptr && ++w->deferred_main_ticks >= 256u) {
                Task* dm = w->deferred_main;
                w->deferred_main = nullptr;
                w->deferred_main_ticks = 0;
                return dm;
            }
        }

        ++w->sched_tick;
        if ((w->sched_tick % 61u) == 0) {
            if (Task* g = pop_global_batch(w)) {
                return g;
            }
            if (has_poll_sources() && __atomic_load_n(&poller_active, __ATOMIC_RELAXED) == 0) {
                int32_t zero = 0;
                if (__atomic_compare_exchange_n(&poller_active, &zero, 1, false,
                                                  __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) {
                    __atomic_store_n(&poller_worker, w, __ATOMIC_SEQ_CST);
                    Task* polled = poll_net_and_timers_raw(w, false);
                    __atomic_store_n(&poller_worker, nullptr, __ATOMIC_RELEASE);
                    __atomic_store_n(&poller_active, 0, __ATOMIC_RELEASE);
                    if (polled != nullptr) {
                        if (Task* direct = dispatch_ready_list(w, polled)) {
                            return direct;
                        }
                    }
                }
            }
        }

        if (Task* t = local_pop(w)) {
            return t;
        }
        if (Task* g = pop_global_batch(w)) {
            return g;
        }
        if (w->is_main_worker && w->deferred_main != nullptr) {
            Task* dm = w->deferred_main;
            w->deferred_main = nullptr;
            w->deferred_main_ticks = 0;
            return dm;
        }

        // Work stealing from peers.
        const uint32_t nworkers = __atomic_load_n(&worker_vec_len, __ATOMIC_ACQUIRE);
        if (nworkers > 1) {
            const uint32_t start = next_rand(w) % nworkers;
            for (uint32_t attempt = 0; attempt < 2; ++attempt) {
                for (uint32_t i = 0; i < nworkers; ++i) {
                    Worker* peer = worker_vec[(start + i) % nworkers];
                    if (peer == nullptr || peer == w) {
                        continue;
                    }
                    if (Task* stolen = steal_from(w, peer)) {
                        return stolen;
                    }
                }
            }
        }

        const bool poll_sources = has_poll_sources();
        if (poll_sources && __atomic_load_n(&poller_active, __ATOMIC_ACQUIRE) == 0) {
            int32_t zero = 0;
            if (__atomic_compare_exchange_n(&poller_active, &zero, 1, false,
                                              __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) {
                __atomic_store_n(&poller_worker, w, __ATOMIC_SEQ_CST);
                Task* polled = poll_net_and_timers_raw(w, false);
                __atomic_store_n(&poller_worker, nullptr, __ATOMIC_RELEASE);
                __atomic_store_n(&poller_active, 0, __ATOMIC_RELEASE);
                if (polled != nullptr) {
                    if (Task* direct = dispatch_ready_list(w, polled)) {
                        return direct;
                    }
                    continue;
                }
                if (reclaim_while_idle()) {
                    continue;
                }
                if (Task* polled_blocking = worker_go_idle(w)) {
                    return polled_blocking;
                }
                continue;
            }
        }

        if (reclaim_while_idle()) {
            continue;
        }

        if (nworkers > 1) {
            // Brief userspace spin before parking in epoll/futex to catch bursty spawns.
            bool is_spinning = false;
            const int32_t max_spin = static_cast<int32_t>((target_workers + 1) / 2);
            int32_t cur_spin = __atomic_load_n(&spinning_workers, __ATOMIC_RELAXED);
            while (cur_spin < max_spin) {
                if (__atomic_compare_exchange_n(&spinning_workers, &cur_spin, cur_spin + 1, false,
                                                __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) {
                    is_spinning = true;
                    break;
                }
            }

            if (is_spinning) {
                Task* found = nullptr;
                bool retry_loop = false;
                const uint32_t spin_iters = poll_sources ? 16u : 64u;
                const int spin_pauses = poll_sources ? 8 : 16;
                for (uint32_t spin = 0; spin < spin_iters; ++spin) {
                    for (int p = 0; p < spin_pauses; ++p) {
                        cpu_pause_sched();
                    }
                    if (__atomic_load_n(&stop_requested_flag, __ATOMIC_ACQUIRE) != 0 ||
                        __atomic_load_n(&shutting_down, __ATOMIC_ACQUIRE) ||
                        (w->is_main_worker && __atomic_load_n(&main_ready, __ATOMIC_ACQUIRE) != nullptr) ||
                        (poll_sources && __atomic_load_n(&poller_active, __ATOMIC_RELAXED) == 0)) {
                        retry_loop = true;
                        break;
                    }
                    if (__atomic_load_n(&global_q_len, __ATOMIC_ACQUIRE) > 0) {
                        if (Task* g = pop_global_batch(w)) {
                            found = g;
                            break;
                        }
                    }
                    const uint32_t nw = __atomic_load_n(&worker_vec_len, __ATOMIC_ACQUIRE);
                    const uint32_t spin_start = next_rand(w) % nw;
                    for (uint32_t i = 0; i < nw; ++i) {
                        Worker* peer = worker_vec[(spin_start + i) % nw];
                        if (peer == nullptr || peer == w) {
                            continue;
                        }
                        if (Task* stolen = steal_from(w, peer)) {
                            found = stolen;
                            break;
                        }
                    }
                    if (found != nullptr) {
                        break;
                    }
                }
                const int32_t rem_spin = __atomic_sub_fetch(&spinning_workers, 1, __ATOMIC_SEQ_CST);
                if (found != nullptr) {
                    if (rem_spin == 0 &&
                        __atomic_load_n(&idle_count, __ATOMIC_RELAXED) > 0 &&
                        (__atomic_load_n(&global_q_len, __ATOMIC_SEQ_CST) > 0 ||
                         __atomic_load_n(&w->q_tail, __ATOMIC_SEQ_CST) !=
                             __atomic_load_n(&w->q_head, __ATOMIC_SEQ_CST))) {
                        wake_one_worker();
                    }
                    return found;
                }
                if (retry_loop) {
                    continue;
                }
                if (rem_spin == 0 &&
                    (__atomic_load_n(&global_q_len, __ATOMIC_SEQ_CST) > 0 ||
                     any_stealable_work(w))) {
                    continue;
                }
            }
        }

        if (Task* polled = worker_go_idle(w)) {
            return polled;
        }
    }
}

void worker_sched_loop(Worker* w) {
    for (;;) {
        Task* next = find_runnable_task(w);
        if (next == nullptr) {
            return;
        }
        hand_off_poller();
        w->current = next;
        ensure_task_scanned(next);
        set_stack_guard(next->stack_guard);
        ctx_switch(&w->sched_sp, next->sp);
        finish_park(w);
    }
}

struct FutexWaitArgs {
    int32_t* word;
    int32_t expected;
    bool requeue;
};

void park_futex_cb(Task* t, void* raw_arg) {
    auto* args = static_cast<FutexWaitArgs*>(raw_arg);
    const uint64_t idx = (reinterpret_cast<uintptr_t>(args->word) >> 2) % kWaitBuckets;
    WaitBucket& bucket = wait_buckets[idx];
    bool still_matches = false;
    {
        Lock lock(bucket.lock);
        if (__atomic_load_n(args->word, __ATOMIC_ACQUIRE) == args->expected) {
            t->wait_addr = args->word;
            t->queue_next = nullptr;
            if (bucket.tail != nullptr) {
                bucket.tail->queue_next = t;
            } else {
                bucket.head = t;
            }
            bucket.tail = t;
            still_matches = true;
        }
    }
    if (!still_matches) {
        enqueue_task(t);
    }
}

void park_drain_cb(Task* t, void*) {
    bool ready = false;
    {
        Lock lock(drain_mutex);
        if (total_live_tasks() <= 1) {
            ready = true;
        } else {
            drain_waiter = t;
        }
    }
    if (ready) {
        enqueue_task(t);
    }
}

struct SemWaitArgs {
    uint32_t* addr;
    bool lifo;
};

inline bool can_sem_acquire(uint32_t* addr) {
    for (;;) {
        uint32_t v = __atomic_load_n(addr, __ATOMIC_ACQUIRE);
        if (v == 0) {
            return false;
        }
        if (__atomic_compare_exchange_n(addr, &v, v - 1, false,
                                          __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
            return true;
        }
    }
}

void park_sem_cb(Task* t, void* raw_arg) {
    auto* args = static_cast<SemWaitArgs*>(raw_arg);
    const uint64_t idx = (reinterpret_cast<uintptr_t>(args->addr) >> 2) % kWaitBuckets;
    WaitBucket& bucket = wait_buckets[idx];
    bool acquired = false;
    {
        Lock lock(bucket.lock);
        if (can_sem_acquire(args->addr)) {
            acquired = true;
        } else {
            t->wait_addr = args->addr;
            if (args->lifo) {
                t->queue_next = bucket.head;
                bucket.head = t;
                if (bucket.tail == nullptr) {
                    bucket.tail = t;
                }
            } else {
                t->queue_next = nullptr;
                if (bucket.tail != nullptr) {
                    bucket.tail->queue_next = t;
                } else {
                    bucket.head = t;
                }
                bucket.tail = t;
            }
        }
    }
    if (acquired) {
        enqueue_task(t);
    }
}

void flush_local_queue(Worker* w) {
    Task* head = nullptr;
    Task* tail = nullptr;
    uint64_t cnt = 0;
    while (Task* t = local_pop(w)) {
        t->queue_next = nullptr;
        if (tail != nullptr) {
            tail->queue_next = t;
        } else {
            head = t;
        }
        tail = t;
        ++cnt;
    }
    if (head != nullptr) {
        push_global_q_list(head, tail, cnt);
    }
}

void heap_access_enter_impl() {
    Worker* self = current_worker();
    for (;;) {
        __atomic_store_n(&self->state, kWorkerBlocked, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&stop_requested_flag, __ATOMIC_SEQ_CST) != 0) {
            notify_world();
            park_gc_loop();
            continue;
        }
        world_mutex.lock();
        if (__atomic_load_n(&stop_requested_flag, __ATOMIC_SEQ_CST) != 0) {
            world_mutex.unlock();
            notify_world();
            park_gc_loop();
            continue;
        }
        __atomic_store_n(&self->state, kWorkerRunning, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&stop_requested_flag, __ATOMIC_SEQ_CST) != 0) {
            world_mutex.unlock();
            continue;
        }
        return;
    }
}

void heap_access_exit_impl() {
    world_mutex.unlock();
}

void for_each_gc_cache_impl(void (*fn)(baf_gc_detail::ThreadGcCache*)) {
    for (Worker* w = __atomic_load_n(&all_workers, __ATOMIC_ACQUIRE); w != nullptr; w = w->next) {
        fn(&w->gc_cache_storage);
    }
}

void sum_gc_pending_impl(uint64_t* objs_out, uint64_t* bytes_out) {
    uint64_t objs = 0;
    uint64_t bytes = 0;
    for (Worker* w = __atomic_load_n(&all_workers, __ATOMIC_ACQUIRE); w != nullptr; w = w->next) {
        objs += __atomic_load_n(&w->gc_cache_storage.pending_objs, __ATOMIC_RELAXED);
        bytes += __atomic_load_n(&w->gc_cache_storage.pending_bytes, __ATOMIC_RELAXED);
    }
    *objs_out = objs;
    *bytes_out = bytes;
}

void stop_world_impl() {
    Worker* self = current_worker();
    __atomic_store_n(&stop_requested_flag, 1, __ATOMIC_SEQ_CST);
    for (;;) {
        const int32_t gen = __atomic_load_n(&world_changed, __ATOMIC_SEQ_CST);
        auto has_running = [self]() {
            for (Worker* w = __atomic_load_n(&all_workers, __ATOMIC_ACQUIRE); w != nullptr; w = w->next) {
                if (w != self && __atomic_load_n(&w->state, __ATOMIC_SEQ_CST) == kWorkerRunning) {
                    return true;
                }
            }
            return false;
        };
        if (!has_running()) {
            return;
        }
        for (int spin = 0; spin < 64; ++spin) {
            cpu_pause_sched();
            if (!has_running()) {
                return;
            }
        }
        if (__atomic_load_n(&world_changed, __ATOMIC_SEQ_CST) == gen) {
            futex_wait(&world_changed, gen);
        }
    }
}

void resume_world_impl() {
    __atomic_store_n(&stop_requested_flag, 0, __ATOMIC_SEQ_CST);
    notify_world();
}

uint32_t running_workers_impl() {
    uint32_t running = 0;
    for (Worker* w = __atomic_load_n(&all_workers, __ATOMIC_ACQUIRE); w != nullptr; w = w->next) {
        running += __atomic_load_n(&w->state, __ATOMIC_RELAXED) == kWorkerRunning;
    }
    return running;
}

void park_for_gc_impl() {
    park_worker_for_gc(current_worker());
}

void set_gc_reclaiming_impl(bool reclaiming) {
    Worker* self = current_worker();
    if (reclaiming) {
        enter_worker_blocked(self);
    } else {
        leave_worker_blocked(self);
    }
}

void task_futex_wait_impl(int32_t* word, int32_t expected) {
    if (__atomic_load_n(word, __ATOMIC_ACQUIRE) != expected) {
        return;
    }
    FutexWaitArgs args{word, expected, false};
    park_current(park_futex_cb, &args);
}

void task_futex_wake_impl(int32_t* word, int32_t count) {
    if (count <= 0) {
        return;
    }
    const uint64_t idx = (reinterpret_cast<uintptr_t>(word) >> 2) % kWaitBuckets;
    WaitBucket& bucket = wait_buckets[idx];
    Task* wake_head = nullptr;
    Task* wake_tail = nullptr;
    {
        Lock lock(bucket.lock);
        Task* prev = nullptr;
        Task* cur = bucket.head;
        while (cur != nullptr && count > 0) {
            Task* next = cur->queue_next;
            if (cur->wait_addr == word) {
                if (prev != nullptr) {
                    prev->queue_next = next;
                } else {
                    bucket.head = next;
                }
                if (bucket.tail == cur) {
                    bucket.tail = prev;
                }
                cur->wait_addr = nullptr;
                cur->queue_next = nullptr;
                if (wake_tail != nullptr) {
                    wake_tail->queue_next = cur;
                } else {
                    wake_head = cur;
                }
                wake_tail = cur;
                --count;
            } else {
                prev = cur;
            }
            cur = next;
        }
    }
    enqueue_task_list(wake_head);
}

int32_t task_sleep_cancellable_impl(int64_t ns) {
    Task* t = current_worker()->current;
    CancelNode* cancel = t->cancel_node;
    const int32_t pre = cancel_node_check_reason(cancel);
    if (pre != BAF_CANCEL_NONE) {
        return pre;
    }
    if (ns <= 0) {
        return BAF_CANCEL_NONE;
    }
    int64_t target = monotonic_ns() + ns;
    if (cancel != nullptr && cancel->deadline_ns > 0 && cancel->deadline_ns < target) {
        target = cancel->deadline_ns;
    }
    CancellableWaitArgs args{nullptr, false, target, cancel};
    t->wake_kind = kWakeNone;
    __atomic_store_n(&t->park_state, kParkRegistering, __ATOMIC_RELEASE);
    park_current(park_cancellable_cb, &args);
    cleanup_cancellable_park(t, args);
    return cancel_node_check_reason(cancel);
}

void task_sleep_ns_impl(int64_t ns) {
    (void)task_sleep_cancellable_impl(ns);
}

bool task_can_spin_impl() {
    if (target_workers <= 1) {
        return false;
    }
    Worker* w = current_worker();
    if (w == nullptr) {
        return false;
    }
    return __atomic_load_n(&w->q_head, __ATOMIC_RELAXED) ==
           __atomic_load_n(&w->q_tail, __ATOMIC_RELAXED);
}

void task_sem_acquire_impl(uint32_t* addr, bool lifo) {
    if (can_sem_acquire(addr)) {
        return;
    }
    SemWaitArgs args{addr, lifo};
    park_current(park_sem_cb, &args);
}

void task_sem_release_impl(uint32_t* addr) {
    const uint64_t idx = (reinterpret_cast<uintptr_t>(addr) >> 2) % kWaitBuckets;
    WaitBucket& bucket = wait_buckets[idx];
    Task* waiter = nullptr;
    {
        Lock lock(bucket.lock);
        Task* prev = nullptr;
        Task* cur = bucket.head;
        while (cur != nullptr) {
            if (cur->wait_addr == addr) {
                if (prev != nullptr) {
                    prev->queue_next = cur->queue_next;
                } else {
                    bucket.head = cur->queue_next;
                }
                if (bucket.tail == cur) {
                    bucket.tail = prev;
                }
                cur->wait_addr = nullptr;
                cur->queue_next = nullptr;
                waiter = cur;
                break;
            }
            prev = cur;
            cur = cur->queue_next;
        }
        if (waiter == nullptr) {
            __atomic_add_fetch(addr, 1, __ATOMIC_RELEASE);
        }
    }
    if (waiter != nullptr) {
        enqueue_task(waiter);
    }
}

void mark_task_roots_impl(BafGcMarkCb mark, void* ctx) {
    for (uint64_t i = 0; i < global_root_count; ++i) {
        mark(*global_roots[i], ctx);
    }
    for (Task* t = all_tasks; t != nullptr; t = t->all_next) {
        scan_task_frames(t, mark, ctx);
    }
}

// Runs in the opening pause.
void mark_open_roots_impl(BafGcMarkCb mark, void* ctx) {
    for (uint64_t i = 0; i < global_root_count; ++i) {
        mark(*global_roots[i], ctx);
    }
    const uint64_t epoch = task_scan_epoch + 2;
    __atomic_store_n(&task_scan_epoch, epoch, __ATOMIC_RELAXED);
    // Tasks on workers, including any blocked in a system call, may change
    // their frames once the world resumes.
    for (Worker* w = __atomic_load_n(&all_workers, __ATOMIC_ACQUIRE); w != nullptr; w = w->next) {
        Task* t = w->current;
        if (t != nullptr && t->scan_epoch != epoch) {
            scan_task_frames(t, mark, ctx);
            t->scan_epoch = epoch;
        }
    }
    Lock lock(tasks_mutex);
    __atomic_store_n(&scan_cursor, all_tasks, __ATOMIC_RELEASE);
}

struct ParkedBatch {
    Task* tasks[64];
    uint64_t count;
};

void walk_parked_batch(BafGcMarkCb mark, void* ctx, void* arg) {
    auto* batch = static_cast<ParkedBatch*>(arg);
    for (uint64_t i = 0; i < batch->count; ++i) {
        scan_task_frames(batch->tasks[i], mark, ctx);
    }
}

uint64_t scan_parked_tasks_impl(uint64_t max_tasks) {
    if (__atomic_load_n(&scan_cursor, __ATOMIC_ACQUIRE) == nullptr) {
        return 0;
    }
    ParkedBatch batch;
    batch.count = 0;
    const uint64_t limit = max_tasks < 64 ? max_tasks : 64;
    const uint64_t epoch = __atomic_load_n(&task_scan_epoch, __ATOMIC_RELAXED);
    __atomic_add_fetch(&task_scans_inflight, 1, __ATOMIC_SEQ_CST);
    {
        Lock lock(tasks_mutex);
        Task* t = scan_cursor;
        for (; t != nullptr && batch.count < limit; t = t->all_next) {
            uint64_t seen = __atomic_load_n(&t->scan_epoch, __ATOMIC_ACQUIRE);
            if ((seen & ~kScanBusy) != epoch &&
                __atomic_compare_exchange_n(&t->scan_epoch, &seen, epoch | kScanBusy, false, __ATOMIC_ACQ_REL,
                                            __ATOMIC_RELAXED)) {
                batch.tasks[batch.count++] = t;
            }
        }
        __atomic_store_n(&scan_cursor, t, __ATOMIC_RELEASE);
    }
    uint64_t words = 0;
    if (batch.count != 0) {
        words = baf_gc_detail::shade_roots(walk_parked_batch, &batch);
        for (uint64_t i = 0; i < batch.count; ++i) {
            __atomic_store_n(&batch.tasks[i]->scan_epoch, epoch, __ATOMIC_RELEASE);
        }
    }
    __atomic_sub_fetch(&task_scans_inflight, 1, __ATOMIC_SEQ_CST);
    // Tasks without roots still count as progress.
    return words + batch.count;
}

bool task_scans_pending_impl() {
    return __atomic_load_n(&task_scans_inflight, __ATOMIC_SEQ_CST) != 0 ||
           __atomic_load_n(&scan_cursor, __ATOMIC_SEQ_CST) != nullptr;
}

void shutdown_task_resources_impl() {
    __atomic_store_n(&shutting_down, true, __ATOMIC_SEQ_CST);
    wake_all_workers();
    // Cached tasks are freed below. Let markers finish the ones they hold, and
    // give them no more.
    {
        Lock lock(tasks_mutex);
        __atomic_store_n(&scan_cursor, nullptr, __ATOMIC_RELEASE);
    }
    while (__atomic_load_n(&task_scans_inflight, __ATOMIC_SEQ_CST) != 0) {
        cpu_pause_sched();
    }

    // Wait for all background OS worker threads to exit.
    for (uint32_t i = 1; i < worker_vec_len; ++i) {
        Worker* w = worker_vec[i];
        if (w != nullptr) {
            for (int32_t tid = __atomic_load_n(&w->tid, __ATOMIC_ACQUIRE); tid != 0;
                 tid = __atomic_load_n(&w->tid, __ATOMIC_ACQUIRE)) {
                futex_wait(&w->tid, tid, false);
            }
            if (w->sched_stack != nullptr) {
                baf_sys_munmap(w->sched_stack, kWorkerMappingBytes);
            }
            if (w->sig_stack != nullptr) {
                baf_sys_munmap(w->sig_stack, kSigMappingBytes);
            }
            flush_seg_cache(w);
            while (w->local_free_head != nullptr) {
                Task* t = w->local_free_head;
                w->local_free_head = t->queue_next;
                free_task_stack(nullptr, t);
                baf_os_free(t);
            }
            baf_os_free(w);
            worker_vec[i] = nullptr;
        }
    }

    baf_rt_threaded = false;
    baf_thread_detail::hooks = TaskHooks{};
    __atomic_store_n(&stop_requested_flag, 0, __ATOMIC_RELAXED);

    if (epfd >= 0) {
        (void)syscall(SYS_close, static_cast<uint64_t>(epfd));
        epfd = -1;
    }
    if (wake_efd >= 0) {
        (void)syscall(SYS_close, static_cast<uint64_t>(wake_efd));
        wake_efd = -1;
    }

    while (main_worker.local_free_head != nullptr) {
        Task* t = main_worker.local_free_head;
        main_worker.local_free_head = t->queue_next;
        free_task_stack(nullptr, t);
        baf_os_free(t);
    }
    while (global_free_tasks != nullptr) {
        Task* t = global_free_tasks;
        global_free_tasks = t->queue_next;
        free_task_stack(nullptr, t);
        baf_os_free(t);
    }
    flush_seg_cache(&main_worker);
    global_free_count = 0;

    if (main_worker.sched_stack != nullptr) {
        baf_sys_munmap(main_worker.sched_stack, kWorkerMappingBytes);
        main_worker.sched_stack = nullptr;
    }

    if (timer_heap != nullptr) {
        baf_sys_munmap(timer_heap, timer_cap * sizeof(Task*));
        timer_heap = nullptr;
    }
    timer_len = 0;
    timer_cap = 0;

    while (g_poll_slabs != nullptr) {
        PollSlab* next = g_poll_slabs->next;
        baf_sys_munmap(g_poll_slabs, g_poll_slabs->bytes);
        g_poll_slabs = next;
    }
    g_poll_free = nullptr;

    all_workers = &main_worker;
    worker_vec_len = 0;
    worker_vec[0] = nullptr;
    num_workers_created = 1;
    active_nonblocked_workers = 1;
    idle_head = nullptr;
    idle_count = 0;
    spinning_workers = 0;
    main_ready = nullptr;
    main_pinned = true;
    global_q_head = nullptr;
    global_q_tail = nullptr;
    global_q_len = 0;
    all_tasks = &main_task;
    drain_waiter = nullptr;
    drain_active = 0;
    poller_active = 0;
    poller_handoff = 0;
    idle_reclaimer_active = 0;
    poller_worker = nullptr;
    poller_wake_pending = 0;
    netpoll_open_count = 0;
    shutting_down = false;
    main_worker = Worker{};
    main_task = Task{};
    global_roots = nullptr;
    global_root_count = 0;
}

} // namespace

namespace baf_thread_detail {

PollDesc* netpoll_open(int64_t fd, bool want_write) {
    PollDesc* pd = nullptr;
    {
        Lock lock(g_poll_mutex);
        if (g_poll_free == nullptr) {
            constexpr uint64_t kSlabBytes = 64 * 1024;
            uint8_t* raw = static_cast<uint8_t*>(baf_sys_mmap(kSlabBytes));
            if (raw == nullptr) {
                baf_gc_detail::panic_gc("panic: out of memory allocating netpoller slab", 0, false);
            }
            auto* slab = reinterpret_cast<PollSlab*>(raw);
            slab->next = g_poll_slabs;
            slab->bytes = kSlabBytes;
            g_poll_slabs = slab;

            const uint64_t hdr = (sizeof(PollSlab) + 15) & ~uint64_t(15);
            const uint64_t stride = (sizeof(PollDesc) + 15) & ~uint64_t(15);
            for (uint64_t off = hdr; off + stride <= kSlabBytes; off += stride) {
                auto* item = reinterpret_cast<PollDesc*>(raw + off);
                item->free_next = g_poll_free;
                g_poll_free = item;
            }
        }
        pd = g_poll_free;
        g_poll_free = pd->free_next;
    }

    pd->mutex = Mutex{};
    pd->read_ready = 0;
    pd->write_ready = 0;
    pd->write_registered = want_write ? 1 : 0;
    pd->closing = false;
    pd->read_waiters = nullptr;
    pd->write_waiters = nullptr;
    pd->free_next = nullptr;

    struct epoll_event ev{};
    ev.events = static_cast<uint32_t>(EPOLLIN | EPOLLRDHUP | EPOLLET) |
                (want_write ? static_cast<uint32_t>(EPOLLOUT) : 0U);
    ev.data.ptr = pd;
    const int64_t rc = syscall(SYS_epoll_ctl, static_cast<uint64_t>(epfd), EPOLL_CTL_ADD,
                               static_cast<uint64_t>(fd), reinterpret_cast<uint64_t>(&ev));
    if (rc < 0) {
        netpoll_free(pd);
        return nullptr;
    }
    __atomic_add_fetch(&netpoll_open_count, 1, __ATOMIC_RELEASE);
    return pd;
}

bool netpoll_enable_write(PollDesc* pd, int64_t fd) {
    if (pd == nullptr || fd < 0 || epfd < 0) {
        return false;
    }
    if (__atomic_load_n(&pd->write_registered, __ATOMIC_ACQUIRE) != 0) {
        return false;
    }
    Lock lock(pd->mutex);
    if (pd->write_registered != 0 || pd->closing) {
        return false;
    }
    struct epoll_event ev{};
    ev.events = EPOLLIN | EPOLLOUT | EPOLLRDHUP | EPOLLET;
    ev.data.ptr = pd;
    const int64_t rc = syscall(SYS_epoll_ctl, static_cast<uint64_t>(epfd), EPOLL_CTL_MOD,
                               static_cast<uint64_t>(fd), reinterpret_cast<uint64_t>(&ev));
    if (rc < 0) {
        return false;
    }
    __atomic_store_n(&pd->write_registered, 1, __ATOMIC_RELEASE);
    return true;
}

int32_t netpoll_wait_impl(PollDesc* pd, bool is_write) {
    Task* t = current_worker()->current;
    CancelNode* cancel = t->cancel_node;
    const int32_t pre = cancel_node_check_reason(cancel);
    if (pre != BAF_CANCEL_NONE) {
        return pre;
    }
    if (pd == nullptr) {
        return BAF_CANCEL_NONE;
    }
    uint32_t* ready_flag = is_write ? &pd->write_ready : &pd->read_ready;
    if (__atomic_exchange_n(ready_flag, 0, __ATOMIC_ACQ_REL) != 0) {
        return cancel_node_check_reason(cancel);
    }
    const int64_t deadline = (cancel != nullptr) ? cancel->deadline_ns : 0;
    CancellableWaitArgs args{pd, is_write, deadline, cancel};
    t->wake_kind = kWakeNone;
    __atomic_store_n(&t->park_state, kParkRegistering, __ATOMIC_RELEASE);
    park_current(park_cancellable_cb, &args);
    const bool woke_by_poll = (t->wake_kind == kWakePoll);
    cleanup_cancellable_park(t, args);
    const int32_t reason = cancel_node_check_reason(cancel);
    if (reason != BAF_CANCEL_NONE && woke_by_poll) {
        Lock lock(pd->mutex);
        if (is_write) {
            __atomic_store_n(&pd->write_ready, 1, __ATOMIC_RELEASE);
        } else {
            __atomic_store_n(&pd->read_ready, 1, __ATOMIC_RELEASE);
        }
    }
    return reason;
}

int32_t netpoll_wait_read(PollDesc* pd) {
    return netpoll_wait_impl(pd, false);
}

int32_t netpoll_wait_write(PollDesc* pd) {
    return netpoll_wait_impl(pd, true);
}

// The innermost cancel scope of a program that never spawns tasks. Other
// programs keep it on each task.
CancelNode* unthreaded_cancel_node = nullptr;

int32_t task_check_cancel() {
    if (!baf_rt_threaded) {
        return cancel_node_check_reason(unthreaded_cancel_node);
    }
    Worker* w = current_worker();
    if (w == nullptr || w->current == nullptr) {
        return BAF_CANCEL_NONE;
    }
    return cancel_node_check_reason(w->current->cancel_node);
}

void netpoll_close(PollDesc* pd, int64_t fd) {
    if (pd == nullptr) {
        return;
    }
    if (fd >= 0 && epfd >= 0) {
        (void)syscall(SYS_epoll_ctl, static_cast<uint64_t>(epfd), EPOLL_CTL_DEL,
                      static_cast<uint64_t>(fd), 0);
    }
    Task* to_wake = nullptr;
    bool did_close = false;
    {
        Lock lock(pd->mutex);
        did_close = !pd->closing;
        pd->closing = true;
        auto* r = static_cast<Task*>(pd->read_waiters);
        pd->read_waiters = nullptr;
        while (r != nullptr) {
            Task* next = r->poll_next;
            r->poll_prev = nullptr;
            r->poll_next = nullptr;
            r->wait_pd = nullptr;
            if (claim_cancellable_wake(r)) {
                r->wake_kind = kWakePoll;
                r->queue_next = to_wake;
                to_wake = r;
            }
            r = next;
        }
        auto* w = static_cast<Task*>(pd->write_waiters);
        pd->write_waiters = nullptr;
        while (w != nullptr) {
            Task* next = w->poll_next;
            w->poll_prev = nullptr;
            w->poll_next = nullptr;
            w->wait_pd = nullptr;
            if (claim_cancellable_wake(w)) {
                w->wake_kind = kWakePoll;
                w->queue_next = to_wake;
                to_wake = w;
            }
            w = next;
        }
    }
    if (did_close) {
        __atomic_sub_fetch(&netpoll_open_count, 1, __ATOMIC_RELEASE);
    }
    enqueue_task_list(to_wake);
}

void netpoll_free(PollDesc* pd) {
    if (pd == nullptr) {
        return;
    }
    {
        Lock lock(pd->mutex);
        pd->closing = false;
        pd->read_ready = 0;
        pd->write_ready = 0;
        pd->write_registered = 0;
        pd->read_waiters = nullptr;
        pd->write_waiters = nullptr;
    }
    Lock lock(g_poll_mutex);
    pd->free_next = g_poll_free;
    g_poll_free = pd;
}

// Installs the stack overflow handler for the main thread. Every program
// calls this from baf_rt_init, whether or not it spawns tasks.
void install_main_overflow_handler() {
    install_main_sig_stack();
    install_overflow_handler();
}

} // namespace baf_thread_detail

extern "C" {

void baf_task_init(void* const* const* roots, uint64_t count) {
    main_task = Task{};
    main_task.is_main = true;

    main_worker = Worker{};
    main_worker.self = &main_worker;
    main_worker.current = &main_task;
    main_worker.gc_cache = &main_worker.gc_cache_storage;
    main_worker.sched_stack = map_stack(kWorkerMappingBytes, kGuardBytes);
    if (main_worker.sched_stack == nullptr) {
        baf_gc_detail::panic_gc("panic: out of memory allocating scheduler stack", 0, false);
    }
    main_worker.sched_sp = init_context(
        static_cast<uint8_t*>(main_worker.sched_stack) + kWorkerMappingBytes,
        worker0_sched_entry);
    main_worker.rng_state = 0x12345678u;
    main_worker.id = 0;
    main_worker.is_main_worker = true;
    main_worker.state = kWorkerRunning;
    main_worker.live_delta = 1;

    all_workers = &main_worker;
    worker_vec[0] = &main_worker;
    worker_vec_len = 1;
    target_workers = cpu_count();
    num_workers_created = 1;
    active_nonblocked_workers = 1;

    all_tasks = &main_task;
    drain_active = 0;
    shutting_down = false;
    main_pinned = true;

    epfd = syscall(SYS_epoll_create1, EPOLL_CLOEXEC);
    if (epfd < 0) {
        baf_gc_detail::panic_gc("panic: could not create epoll instance, Linux errno ", -epfd, true);
    }
    wake_efd = syscall(SYS_eventfd2, 0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (wake_efd < 0) {
        baf_gc_detail::panic_gc("panic: could not create eventfd, Linux errno ", -wake_efd, true);
    }
    struct epoll_event ev{};
    ev.events = EPOLLIN | EPOLLET;
    ev.data.u64 = 0;
    const int64_t ctl_rc = syscall(SYS_epoll_ctl, static_cast<uint64_t>(epfd), EPOLL_CTL_ADD,
                                   static_cast<uint64_t>(wake_efd), reinterpret_cast<uint64_t>(&ev));
    if (ctl_rc < 0) {
        baf_gc_detail::panic_gc("panic: could not register eventfd with epoll, Linux errno ", -ctl_rc, true);
    }

    global_roots = roots;
    global_root_count = count;
    if (!set_thread_pointer(&main_worker)) {
        baf_gc_detail::panic_gc("panic: could not initialize native tasks", 0, false);
    }
    // baf_rt_init already gave the main thread its alternate stack and
    // installed the overflow handler; the main worker owns no signal stack.
    main_worker.sig_stack = nullptr;
    __atomic_store_n(&tasks_started, true, __ATOMIC_RELEASE);
    baf_thread_detail::hooks = TaskHooks{
        heap_access_enter_impl,
        heap_access_exit_impl,
        for_each_gc_cache_impl,
        sum_gc_pending_impl,
        stop_world_impl,
        resume_world_impl,
        running_workers_impl,
        mark_task_roots_impl,
        shutdown_task_resources_impl,
        park_for_gc_impl,
        set_gc_reclaiming_impl,
        task_futex_wait_impl,
        task_futex_wake_impl,
        task_sleep_ns_impl,
        task_can_spin_impl,
        task_sem_acquire_impl,
        task_sem_release_impl,
        baf_task_block_begin,
        baf_task_block_end,
        mark_open_roots_impl,
        scan_parked_tasks_impl,
        task_scans_pending_impl,
    };
    baf_rt_threaded = true;
}

void park_yield_cb(Task* t, void* raw_w) {
    auto* w = static_cast<Worker*>(raw_w);
    if (main_pinned_now(t)) {
        w->deferred_main = t;
        w->deferred_main_ticks = 0;
    } else {
        local_push_or_overflow(w, t);
    }
}

// Lets any worker run the main task once it has spawned a task.
inline void unpin_main(Worker* w) {
    if (w != nullptr && w->current != nullptr && w->current->is_main &&
        __atomic_load_n(&main_pinned, __ATOMIC_RELAXED)) {
        __atomic_store_n(&main_pinned, false, __ATOMIC_RELEASE);
    }
}

// Moves the main task, which runs on another worker, to the main worker.
void park_to_main_worker_cb(Task* t, void*) {
    __atomic_store_n(&main_ready, t, __ATOMIC_RELEASE);
    wake_main_worker();
}

inline void maybe_yield_single_worker(Worker* w) {
    if (w != nullptr && target_workers == 1 &&
        (__atomic_load_n(&w->q_tail, __ATOMIC_RELAXED) -
         __atomic_load_n(&w->q_head, __ATOMIC_RELAXED)) >= kMaxCachedTasksLocal) {
        park_current(park_yield_cb, w);
    }
}

void baf_task_spawn_scoped(BafTaskFn fn, void* env, uint64_t cancel_handle) {
    Worker* w = current_worker();
    unpin_main(w);
    Task* t = alloc_task_and_stack(w);
    if (t == nullptr) {
        baf_gc_detail::panic_gc("panic: out of memory creating task", 0, false);
    }
    t->fn = fn;
    t->env = env;
    t->roots = nullptr;
    t->locals = (w != nullptr && w->current != nullptr) ? w->current->locals : nullptr;
    __atomic_store_n(&t->cancel_node, reinterpret_cast<CancelNode*>(cancel_handle), __ATOMIC_RELEASE);
    t->sp = init_context(task_stack_top(t), task_entry);
    if (w != nullptr) {
        __atomic_store_n(&w->live_delta, w->live_delta + 1, __ATOMIC_RELEASE);
    }
    enqueue_task(t);
    maybe_yield_single_worker(w);
}

void baf_task_spawn_child(BafTaskChildFn runner, void* state, void* fn_ptr, void* env_ptr, uint64_t cancel_handle) {
    Worker* w = current_worker();
    unpin_main(w);
    Task* t = alloc_task_and_stack(w);
    if (t == nullptr) {
        baf_gc_detail::panic_gc("panic: out of memory creating task", 0, false);
    }
    t->child_runner = runner;
    t->scope_state = state;
    t->child_fn = fn_ptr;
    t->env = env_ptr;
    t->fn = nullptr;
    t->roots = nullptr;
    t->locals = (w != nullptr && w->current != nullptr) ? w->current->locals : nullptr;
    __atomic_store_n(&t->cancel_node, reinterpret_cast<CancelNode*>(cancel_handle), __ATOMIC_RELEASE);
    t->sp = init_context(task_stack_top(t), task_entry);
    if (w != nullptr) {
        __atomic_store_n(&w->live_delta, w->live_delta + 1, __ATOMIC_RELEASE);
    }
    enqueue_task(t);
    maybe_yield_single_worker(w);
}

uint64_t baf_task_cancel_enter(int64_t deadline_ns, bool has_deadline, bool shielded, uint64_t* prev_out) {
    Task* cur = nullptr;
    CancelNode* prev = nullptr;
    if (baf_rt_threaded) {
        Worker* w = current_worker();
        if (w != nullptr && w->current != nullptr) {
            cur = w->current;
            prev = cur->cancel_node;
        }
    } else {
        prev = unthreaded_cancel_node;
    }
    if (prev_out != nullptr) {
        *prev_out = reinterpret_cast<uint64_t>(prev);
    }

    auto* node = static_cast<CancelNode*>(baf_os_alloc(sizeof(CancelNode)));
    if (node == nullptr) {
        baf_gc_detail::panic_gc("panic: out of memory allocating cancel scope", 0, false);
    }
    *node = CancelNode{};
    node->shielded = shielded;

    int64_t eff_deadline = 0;
    if (has_deadline) {
        eff_deadline = deadline_ns > 0 ? deadline_ns : 1;
    }

    if (!shielded && prev != nullptr) {
        Lock lock(prev->mutex);
        int32_t p_state = __atomic_load_n(&prev->state, __ATOMIC_ACQUIRE);
        if (p_state == BAF_CANCEL_NONE && prev->deadline_ns > 0 && monotonic_ns() >= prev->deadline_ns) {
            p_state = BAF_CANCEL_DEADLINE;
        }
        if (prev->deadline_ns > 0 && (eff_deadline == 0 || prev->deadline_ns < eff_deadline)) {
            eff_deadline = prev->deadline_ns;
        }
        node->state = p_state;
        node->parent = prev;
        node->next_sibling = prev->first_child;
        if (prev->first_child != nullptr) {
            prev->first_child->prev_sibling = node;
        }
        prev->first_child = node;
    }

    node->deadline_ns = eff_deadline;
    if (node->state == BAF_CANCEL_NONE && eff_deadline > 0 && monotonic_ns() >= eff_deadline) {
        node->state = BAF_CANCEL_DEADLINE;
    }

    if (cur != nullptr) {
        __atomic_store_n(&cur->cancel_node, node, __ATOMIC_RELEASE);
    } else if (!baf_rt_threaded) {
        unthreaded_cancel_node = node;
    }
    return reinterpret_cast<uint64_t>(node);
}

void baf_task_cancel_exit(uint64_t cancel_handle, uint64_t prev_handle) {
    if (baf_rt_threaded) {
        Worker* w = current_worker();
        if (w != nullptr && w->current != nullptr) {
            __atomic_store_n(&w->current->cancel_node, reinterpret_cast<CancelNode*>(prev_handle), __ATOMIC_RELEASE);
        }
    } else {
        unthreaded_cancel_node = reinterpret_cast<CancelNode*>(prev_handle);
    }
    auto* node = reinterpret_cast<CancelNode*>(cancel_handle);
    if (node == nullptr) {
        return;
    }
    if (node->parent != nullptr) {
        Lock lock(node->parent->mutex);
        if (node->prev_sibling != nullptr) {
            node->prev_sibling->next_sibling = node->next_sibling;
        } else if (node->parent->first_child == node) {
            node->parent->first_child = node->next_sibling;
        }
        if (node->next_sibling != nullptr) {
            node->next_sibling->prev_sibling = node->prev_sibling;
        }
        node->prev_sibling = nullptr;
        node->next_sibling = nullptr;
        node->parent = nullptr;
    }
    {
        // Drain any concurrent cancel_node_trigger() scan of all_tasks before freeing node.
        Lock lock(tasks_mutex);
    }
    baf_os_free(node);
}

void baf_task_cancel(uint64_t cancel_handle, int32_t reason) {
    if (reason == BAF_CANCEL_NONE) {
        reason = BAF_CANCEL_CANCELED;
    }
    cancel_node_trigger(reinterpret_cast<CancelNode*>(cancel_handle), reason);
}

int32_t baf_task_cancel_reason(uint64_t cancel_handle) {
    return cancel_node_check_reason(reinterpret_cast<CancelNode*>(cancel_handle));
}

int32_t baf_task_current_cancel_reason(void) {
    return baf_thread_detail::task_check_cancel();
}

int64_t baf_task_unthreaded_deadline(void) {
    if (baf_rt_threaded || unthreaded_cancel_node == nullptr) {
        return 0;
    }
    return unthreaded_cancel_node->deadline_ns;
}

void* baf_task_locals(void) {
    if (!baf_rt_threaded) {
        return nullptr;
    }
    Worker* w = current_worker();
    return (w != nullptr && w->current != nullptr) ? w->current->locals : nullptr;
}

void baf_task_set_locals(void* head) {
    if (!baf_rt_threaded) {
        return;
    }
    Worker* w = current_worker();
    if (w != nullptr && w->current != nullptr) {
        w->current->locals = head;
    }
}

int32_t baf_task_sleep_cancellable(int64_t ns) {
    if (baf_rt_threaded) {
        return task_sleep_cancellable_impl(ns);
    }
    const int32_t pre = cancel_node_check_reason(unthreaded_cancel_node);
    if (pre != BAF_CANCEL_NONE) {
        return pre;
    }
    const int64_t deadline = baf_task_unthreaded_deadline();
    if (deadline > 0) {
        const int64_t left = deadline - monotonic_ns();
        ns = left < ns ? left : ns;
    }
    baf_time_sleep_ns(ns);
    return cancel_node_check_reason(unthreaded_cancel_node);
}

void baf_task_block_begin(void) {
    Worker* self = current_worker();
    flush_local_queue(self);
    const int32_t running = __atomic_sub_fetch(&active_nonblocked_workers, 1, __ATOMIC_SEQ_CST);
    // A worker must stay free to run queued tasks and, while timers or the
    // netpoller have waiters, to poll for them: with every worker blocked, a
    // sleeping task would not wake until a system call returned.
    if (__atomic_load_n(&global_q_len, __ATOMIC_SEQ_CST) > 0 ||
        __atomic_load_n(&main_ready, __ATOMIC_SEQ_CST) != nullptr ||
        (running <= 0 && __atomic_load_n(&poller_active, __ATOMIC_SEQ_CST) == 0 && has_poll_sources())) {
        wake_one_worker(true);
    }
    __atomic_store_n(&self->state, kWorkerBlocked, __ATOMIC_SEQ_CST);
    if (__builtin_expect(__atomic_load_n(&stop_requested_flag, __ATOMIC_SEQ_CST) != 0, 0)) {
        notify_world();
    }
}

void baf_task_block_end(void) {
    Worker* self = current_worker();
    __atomic_add_fetch(&active_nonblocked_workers, 1, __ATOMIC_RELAXED);
    __atomic_store_n(&self->state, kWorkerRunning, __ATOMIC_SEQ_CST);
    if (__builtin_expect(__atomic_load_n(&stop_requested_flag, __ATOMIC_SEQ_CST) != 0, 0)) {
        park_worker_for_gc(self);
    }
}

uint64_t baf_netpoll_open(int64_t fd, bool want_write) {
    return reinterpret_cast<uint64_t>(baf_thread_detail::netpoll_open(fd, want_write));
}

bool baf_netpoll_enable_write(uint64_t pd, int64_t fd) {
    return baf_thread_detail::netpoll_enable_write(reinterpret_cast<PollDesc*>(pd), fd);
}

int32_t baf_netpoll_wait_read(uint64_t pd) {
    return baf_thread_detail::netpoll_wait_read(reinterpret_cast<PollDesc*>(pd));
}

int32_t baf_netpoll_wait_write(uint64_t pd) {
    return baf_thread_detail::netpoll_wait_write(reinterpret_cast<PollDesc*>(pd));
}

void baf_netpoll_close(uint64_t pd, int64_t fd) {
    baf_thread_detail::netpoll_close(reinterpret_cast<PollDesc*>(pd), fd);
}

void baf_netpoll_free(uint64_t pd) {
    baf_thread_detail::netpoll_free(reinterpret_cast<PollDesc*>(pd));
}

void baf_task_drain(void) {
    // Shutdown, which follows the last drain, must run on the main thread.
    Worker* w = current_worker();
    if (w != nullptr && w->current != nullptr && w->current->is_main) {
        __atomic_store_n(&main_pinned, true, __ATOMIC_RELEASE);
        if (!w->is_main_worker) {
            park_current(park_to_main_worker_cb, nullptr);
        }
    }
    __atomic_store_n(&drain_active, 1, __ATOMIC_SEQ_CST);
    while (total_live_tasks() > 1) {
        park_current(park_drain_cb, nullptr);
    }
    __atomic_store_n(&drain_active, 0, __ATOMIC_RELEASE);
}

} // extern "C"

#if BAF_SEGMENTED_STACKS

// The thread pointer from process start until baf_task_init, so the stack
// check in every function reads a limit of 0. _start installs it.
extern "C" baf_thread_detail::WorkerHeader baf_boot_tls;
baf_thread_detail::WorkerHeader baf_boot_tls{};

// Finds or makes the segment a function that needs `need` bytes past the
// limit continues on, after the one task t runs on. Runs on the worker's
// scheduler stack, with the stack limit 0. fp and ra are the frame record and
// the return address of __morestack's caller, for the overflow trace.
extern "C" [[gnu::used]] void* baf_morestack_slow(void* raw_task, uint64_t need, uintptr_t fp, uintptr_t ra) {
    auto* t = static_cast<Task*>(raw_task);
    Worker* w = current_worker();
    StackSeg* cur = t->seg;
    if (cur->next != nullptr) {
        // Cached, but too small for this frame.
        release_spare_segs(w, t);
    }
    uint64_t want = need + kSegReserve;
    if (want < cur->size * 2) {
        want = cur->size * 2;
    }
    const uint32_t cls = seg_class_for(want);
    const uint64_t size = uint64_t{1} << (cls + kSegMinShift);
    if (cls >= kSegClasses || t->stack_bytes + size > kTaskStackBytes) {
        write_overflow("panic: stack overflow (task stack limit is 64 MiB)\n");
        baf_trace_detail::print_trace_from(ra, fp);
        baf_sys_exit(1);
    }
    StackSeg* s = alloc_seg(w, cls);
    if (s == nullptr) {
        write_overflow("panic: out of memory growing task stack\n");
        baf_sys_exit(1);
    }
    s->prev = cur;
    cur->next = s;
    t->stack_bytes += s->size;
    return s;
}

// Called by a function's prologue when its frame does not fit above the
// stack limit, with the frame size in r10 and the size of its stack
// arguments in r11. The return address points at a ret that follows the
// call; the function's body starts one byte later.
//
// On the current segment, __morestack leaves a frame record whose return
// address is the function's caller, so frame-pointer walks pass through.
// It copies the stack arguments to the top of the next segment and calls the
// body there. When the body returns, it switches back and returns through
// the function's ret, which keeps call and return predictions paired.
//
// Only rax, r10 and r11 are free on entry; the argument registers are kept.
extern "C" BAF_NO_SPLIT_STACK [[gnu::naked, gnu::used]] void __morestack() {
    asm volatile(
        "pop %%rax\n"                    // RA, the function's ret
        "push %%rbp\n"                   // frame record: caller's rbp, caller's return address
        "mov %%rsp, %%rbp\n"
        "push %%rax\n"                   // -8(%%rbp): RA
        "push %%rdi\n"                   // -16
        "push %%rsi\n"                   // -24
        "push %%rdx\n"                   // -32
        "push %%rcx\n"                   // -40
        "mov %%fs:8, %%rdi\n"            // Task*
        "mov %c[seg](%%rdi), %%rsi\n"    // current segment
        "mov 8(%%rsi), %%rdx\n"          // cached next segment
        "lea 32(%%r10,%%r11), %%rcx\n"   // bytes needed above the next limit
        "test %%rdx, %%rdx\n"
        "jz 2f\n"
        "mov 24(%%rdx), %%rax\n"
        "sub 16(%%rdx), %%rax\n"
        "cmp %%rcx, %%rax\n"
        "jae 3f\n"
        // Slow path, on the scheduler stack, which is idle while a task runs.
        "2:\n"
        "movq $0, %%fs:112\n"
        "mov %%fs:0, %%rax\n"
        "mov %c[sched_sp](%%rax), %%rax\n"
        "sub $256, %%rax\n"
        "and $-16, %%rax\n"
        "mov %%rax, %%rsp\n"
        "push %%r8\n"
        "push %%r9\n"
        "push %%r10\n"
        "push %%r11\n"
        "sub $128, %%rsp\n"
        "movdqu %%xmm0, 0(%%rsp)\n"
        "movdqu %%xmm1, 16(%%rsp)\n"
        "movdqu %%xmm2, 32(%%rsp)\n"
        "movdqu %%xmm3, 48(%%rsp)\n"
        "movdqu %%xmm4, 64(%%rsp)\n"
        "movdqu %%xmm5, 80(%%rsp)\n"
        "movdqu %%xmm6, 96(%%rsp)\n"
        "movdqu %%xmm7, 112(%%rsp)\n"
        "mov %%rcx, %%rsi\n"
        "mov %%rbp, %%rdx\n"
        "mov -8(%%rbp), %%rcx\n"
        "call baf_morestack_slow\n"
        "movdqu 0(%%rsp), %%xmm0\n"
        "movdqu 16(%%rsp), %%xmm1\n"
        "movdqu 32(%%rsp), %%xmm2\n"
        "movdqu 48(%%rsp), %%xmm3\n"
        "movdqu 64(%%rsp), %%xmm4\n"
        "movdqu 80(%%rsp), %%xmm5\n"
        "movdqu 96(%%rsp), %%xmm6\n"
        "movdqu 112(%%rsp), %%xmm7\n"
        "add $128, %%rsp\n"
        "pop %%r11\n"
        "pop %%r10\n"
        "pop %%r9\n"
        "pop %%r8\n"
        "mov %%rax, %%rdx\n"
        "mov %%fs:8, %%rdi\n"
        "lea -40(%%rbp), %%rsp\n"
        // Switch to segment rdx for task rdi.
        "3:\n"
        "mov %%rbp, 32(%%rdx)\n"         // old_sp: the frame record
        "mov %%rdx, %c[seg](%%rdi)\n"
        "mov 16(%%rdx), %%rax\n"
        "mov %%rax, %c[guard](%%rdi)\n"
        "mov %%rax, %%fs:112\n"
        "mov 24(%%rdx), %%rax\n"
        "sub %%r11, %%rax\n"
        "and $-16, %%rax\n"              // where the stack arguments go
        "xor %%ecx, %%ecx\n"
        "4:\n"
        "cmp %%r11, %%rcx\n"
        "jae 5f\n"
        "mov 16(%%rbp,%%rcx), %%rsi\n"
        "mov %%rsi, (%%rax,%%rcx)\n"
        "add $8, %%rcx\n"
        "jmp 4b\n"
        "5:\n"
        "mov -8(%%rbp), %%r10\n"
        "inc %%r10\n"                    // the body, after the ret
        "mov -16(%%rbp), %%rdi\n"
        "mov -24(%%rbp), %%rsi\n"
        "mov -32(%%rbp), %%rdx\n"
        "mov -40(%%rbp), %%rcx\n"
        "mov %%rax, %%rsp\n"
        "call *%%r10\n"
        // The body returned. Its results may be in rax, rdx, rcx and r8
        // (LLVM returns aggregates of up to four words in registers) and in
        // xmm0 to xmm3, so only rsi, rdi, r10 and r11 are free. The task may
        // have moved to another worker meanwhile.
        "mov %%fs:8, %%r10\n"
        "mov %c[seg](%%r10), %%rsi\n"
        "mov (%%rsi), %%rdi\n"
        "mov %%rdi, %c[seg](%%r10)\n"
        "mov 16(%%rdi), %%r11\n"
        "mov %%r11, %c[guard](%%r10)\n"
        "mov %%r11, %%fs:112\n"
        "mov 32(%%rsi), %%rsp\n"
        "mov -8(%%rsp), %%r11\n"         // RA
        "pop %%rbp\n"
        "push %%r11\n"
        "ret\n"
        ".globl baf_morestack_end\n"
        "baf_morestack_end:\n"
        // lld requires this whenever it links split-stack objects. It would
        // route a function that calls code without split-stack prologues here.
        ".globl __morestack_non_split\n"
        ".set __morestack_non_split, __morestack\n"
        :
        : [seg] "i"(__builtin_offsetof(Task, seg)), [guard] "i"(__builtin_offsetof(Task, stack_guard)),
          [sched_sp] "i"(__builtin_offsetof(Worker, sched_sp)));
}

#endif
