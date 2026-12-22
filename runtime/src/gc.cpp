#include "gc_mark.hpp"
#include "thread_internal.hpp"

#include "sys_internal.hpp"

#include <new>
#include <sys/syscall.h>

namespace baf_gc_detail {

uint32_t g_fast_slot_size = 0;

LargeObj* g_large_objects = nullptr;
LargeObj* g_large_cache_bins[kMaxLargeCachePages + 1] = {};
uint64_t g_large_cache_bytes = 0;
uint64_t g_thread_large_cache_bytes = 0;

uint64_t g_live_objects = 0;
uint64_t g_bytes_allocated = 0;
BafGcCycleStats g_last_cycle = {};

namespace {

struct RetiredMapping {
    RetiredMapping* next;
    uint64_t bytes;
};

baf_thread_detail::Mutex retired_mutex;
RetiredMapping* retired_head = nullptr;
bool retired_ready = false;
uint64_t retired_bytes = 0;

} // namespace

void retire_mapping(void* addr, uint64_t bytes) {
    baf_thread_detail::Lock lock(retired_mutex);
    retired_head = new (addr) RetiredMapping{retired_head, bytes};
    __atomic_fetch_add(&retired_bytes, bytes, __ATOMIC_RELAXED);
    __atomic_store_n(&retired_ready, true, __ATOMIC_RELAXED);
}

bool has_retired_mappings() {
    return __atomic_load_n(&retired_ready, __ATOMIC_RELAXED);
}

bool release_retired_mappings(uint64_t budget) {
    if (!__atomic_load_n(&retired_ready, __ATOMIC_RELAXED)) {
        return false;
    }

    RetiredMapping* first;
    uint64_t bytes = 0;
    {
        baf_thread_detail::Lock lock(retired_mutex);
        first = retired_head;
        RetiredMapping* last = nullptr;
        while (retired_head != nullptr && bytes < budget) {
            last = retired_head;
            bytes += last->bytes;
            retired_head = last->next;
        }
        if (last != nullptr) {
            last->next = nullptr;
        }
        __atomic_store_n(&retired_ready, retired_head != nullptr, __ATOMIC_RELAXED);
    }
    if (bytes == 0) {
        return false;
    }

    // The batch has exclusive ownership of detached mappings and holds no heap lock.
    const auto set_reclaiming = baf_thread_detail::hooks.set_gc_reclaiming;
    if (set_reclaiming != nullptr) {
        set_reclaiming(true);
    }
    while (first != nullptr) {
        RetiredMapping* next = first->next;
        baf_sys_munmap(first, first->bytes);
        first = next;
    }
    __atomic_fetch_sub(&retired_bytes, bytes, __ATOMIC_RELAXED);
    if (set_reclaiming != nullptr) {
        set_reclaiming(false);
    }
    return true;
}

uint64_t retired_mapping_bytes() {
    return __atomic_load_n(&retired_bytes, __ATOMIC_RELAXED);
}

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
    baf_rt_traceback(nullptr);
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
    for (LargeObj* obj = tc->pending_large_head; obj != nullptr; obj = obj->next) {
        ++g_large_count;
        g_large_mapped_bytes += obj->mmap_bytes;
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
    if (baf_gc_marking != 0) {
        flush_shade_buffer(&cache->shaded);
    }
    cache->shaded.count = 0;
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
}

// Returns the alloc_black spans a cache holds to their buckets. The closing
// pause does this, so that tasks reach those spans again only through the
// allocator's slow path, which sweeps a span before handing it out.
void evict_alloc_black_spans(ThreadGcCache* cache) {
    if (cache == nullptr) {
        return;
    }
    const auto evict = [](GcSpan*& span) {
        if (span != nullptr && span->alloc_black) {
            return_span_to_bucket(span);
            span = nullptr;
            return true;
        }
        return false;
    };
    for (uint64_t i = 0; i < kThreadObjCacheSlots; ++i) {
        if (evict(cache->obj_spans[i])) {
            cache->obj_descs[i] = nullptr;
        }
    }
    for (uint64_t i = 0; i < kNumSmallClasses; ++i) {
        (void)evict(cache->noscan_arr_spans[i]);
        (void)evict(cache->scan_arr_spans[i]);
    }
}

void flush_thread_cache(ThreadGcCache* cache) {
    if (cache == nullptr) {
        return;
    }
    flush_thread_cache_for_gc(cache);
    for (uint64_t p = 1; p <= kMaxThreadLargeCachePages; ++p) {
        LargeObj* obj = cache->large_cache_bins[p];
        while (obj != nullptr) {
            LargeObj* next = obj->next;
            if (g_large_cache_bytes + obj->mmap_bytes <= g_large_cache_cap) {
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
    __atomic_store_n(&cache->large_cache_bytes, 0, __ATOMIC_RELAXED);
}

} // namespace baf_gc_detail

namespace {

using namespace baf_gc_detail;

#ifdef BAF_GC_VERIFY
// Collect constantly and always concurrently, to expose missing barriers.
constexpr uint64_t kMinThresholdBytes = 64 * 1024;
constexpr bool kAlwaysConcurrent = true;
#else
constexpr uint64_t kMinThresholdBytes = 4 * 1024 * 1024; // 4 MiB
constexpr bool kAlwaysConcurrent = false;
#endif
constexpr uint64_t kMaxThreadRefillBudget = kSpanSize * 64;
constexpr uint64_t kMarkingThreadBudget = 128 * 1024;
constexpr uint64_t kSweepBatch = 64;
constexpr uint64_t kCatchUpSweepBatch = 1024;
// Heaps up to this size are swept inside the closing pause.
constexpr uint64_t kPausedSweepMaxObjects = 128;
// A heap that marks within this budget never leaves the opening pause.
constexpr int64_t kOpeningDrainNs = 20 * 1000;
constexpr int64_t kClosingDrainNs = 50 * 1000;
constexpr int64_t kAssistSliceNs = 500 * 1000;
constexpr int64_t kForcedSliceNs = 1000 * 1000;
constexpr int64_t kForcedYieldNs = 10 * 1000;
constexpr uint64_t kMinRunwayBytes = 1024 * 1024;

GcSpan* g_fast_span = nullptr;
uint16_t g_fast_start_cursor = 0;
uint32_t g_fast_payload_bytes = 0;

uint64_t g_collections = 0;
BafGcCycleStats g_cycle = {}; // The open cycle. Published to g_last_cycle when it closes.

// Pacing. A cycle opens at g_gc_threshold so that marking finishes near g_gc_goal.
uint64_t g_gc_goal = kMinThresholdBytes;
uint64_t g_runway_permille = 300; // Share of the goal's headroom reserved for marking.
uint64_t g_open_bytes = 0;
uint64_t g_newborn_bytes = 0; // Allocated while the last cycle marked, and kept without being traced.
uint64_t g_assist_runway = kMinRunwayBytes;
uint64_t g_expected_units = 0;
uint64_t g_last_units = 0;
bool g_mark_in_pause = true; // The last cycle finished within the opening pause.
ShadeBuffer g_main_shaded = {};
uint64_t g_gc_threshold = kMinThresholdBytes;
uint64_t g_sweep_live_bytes = 0;
uint64_t g_reclaimed_objects = 0;
uint64_t g_reclaimed_bytes = 0;

// Settings. The heap may grow by goal percent of what the last cycle traced
// before the next cycle completes, or without bound when it is kGoalOff. A
// memory limit caps the goal so that committed memory stays under it, as long
// as the live heap leaves room.
constexpr int64_t kDefaultGoalPercent = 100;
int64_t g_goal_percent = kDefaultGoalPercent;
uint64_t g_memory_limit = 0; // 0: none
uint64_t g_overhead_bytes = 0; // Committed bytes beyond those counted as allocated, at the last cycle close.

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
    return static_cast<uint16_t>(slot_index(span, cur_addr));
}

inline void sync_fast_alloc() {
    GcSpan* s = g_fast_span;
    if (s == nullptr) {
        return;
    }
    const uint16_t new_cursor = fast_alloc_cursor(s);
    if (new_cursor > g_fast_start_cursor) {
        const uint16_t allocated = static_cast<uint16_t>(new_cursor - g_fast_start_cursor);
        if (s->alloc_black) {
            for (uint32_t slot = g_fast_start_cursor; slot < new_cursor; ++slot) {
                __atomic_fetch_or(&s->mark_bits[slot >> 6], 1ULL << (slot & 63), __ATOMIC_RELAXED);
            }
        }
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
    if (baf_gc_marking != 0) {
        return kMarkingThreadBudget; // Return often enough to assist.
    }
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

void set_gc_thresholds(uint64_t live_bytes) {
    uint64_t goal = UINT64_MAX;
    if (g_goal_percent != kGoalOff) {
        // Grow by the goal percent of what was proven reachable. Newborn storage
        // may be mostly garbage, so count it only as far as needed to leave room
        // to allocate.
        const uint64_t pct = static_cast<uint64_t>(g_goal_percent);
        const uint64_t traced = live_bytes > g_newborn_bytes ? live_bytes - g_newborn_bytes : 0;
        const uint64_t grown = traced + traced / 100 * pct;
        const uint64_t floor = live_bytes + live_bytes / 200 * pct;
        goal = grown > floor ? grown : floor;
        uint64_t min_heap = kMinThresholdBytes / 100 * pct;
        min_heap = min_heap > kMinRunwayBytes ? min_heap : kMinRunwayBytes;
        goal = goal > min_heap ? goal : min_heap;
    }
    if (g_memory_limit != 0) {
        const uint64_t budget = g_memory_limit > g_overhead_bytes ? g_memory_limit - g_overhead_bytes : 0;
        // Past the limit, keep enough room that collection does not run continuously.
        const uint64_t runway = live_bytes / 16 > kMinRunwayBytes ? live_bytes / 16 : kMinRunwayBytes;
        const uint64_t cap = budget > live_bytes + runway ? budget : live_bytes + runway;
        goal = goal < cap ? goal : cap;
    }
    g_gc_goal = goal;
    const uint64_t headroom = goal > live_bytes ? goal - live_bytes : 0;
    g_gc_threshold = goal - headroom / 1000 * g_runway_permille;
    // Cache freed storage for reuse in proportion to the room the goal leaves,
    // so that caches shrink with a small heap or a tight memory limit. Reuse
    // spares page faults: at 1x headroom, gc_alloc ran 47% slower.
    const auto cap = [headroom](uint64_t most) {
        // Without a goal or a limit, the headroom is unbounded.
        uint64_t room = headroom > most ? most : headroom * kCacheHeadroomFactor;
        room = room > kMinCacheBytes ? room : kMinCacheBytes;
        return room < most ? room : most;
    };
    g_large_cache_cap = cap(kMaxLargeCacheTotalBytes);
    g_span_cache_cap = cap(kMaxEmptySpanCacheBytes);
    // The cache may have filled under a larger goal. Hand back the excess.
    trim_empty_span_cache(g_span_cache_cap);
}

uint64_t committed_heap_bytes() {
    return active_span_count() * kSpanSize + empty_span_cache_bytes() + g_large_mapped_bytes + g_large_cache_bytes +
           g_thread_large_cache_bytes + retired_mapping_bytes();
}

// Hands cached mappings back for unmapping. Thread caches keep theirs.
void trim_heap_caches() {
    trim_empty_span_cache();
    for (LargeObj*& bin : g_large_cache_bins) {
        while (bin != nullptr) {
            LargeObj* next = bin->next;
            retire_mapping(bin, bin->mmap_bytes);
            bin = next;
        }
    }
    g_large_cache_bytes = 0;
}

void account_lazy_sweep(uint64_t objects_before, uint64_t bytes_before) {
    const uint64_t reclaimed = bytes_before - g_bytes_allocated;
    g_reclaimed_objects += objects_before - g_live_objects;
    g_reclaimed_bytes += reclaimed;
    g_sweep_live_bytes -= reclaimed;
    if (!has_pending_sweep()) {
        set_gc_thresholds(g_sweep_live_bytes);
    }
}

void snapshot_large_cache_bytes() {
    g_thread_large_cache_bytes = 0;
    baf_thread_detail::for_each_thread_gc_cache([](ThreadGcCache* cache) {
        g_thread_large_cache_bytes += __atomic_load_n(&cache->large_cache_bytes, __ATOMIC_RELAXED);
    });
}

void sweep_batch_locked(uint64_t limit) {
    if (has_pending_sweep()) {
        const uint64_t objects_before = g_live_objects;
        const uint64_t bytes_before = g_bytes_allocated;
        snapshot_large_cache_bytes();
        sweep_pending_objects(limit);
        account_lazy_sweep(objects_before, bytes_before);
    }
}

GcSpan* allocation_span(SpanBucket* bucket) {
    if (baf_gc_marking != 0) {
        // Every older span was swept before the cycle opened. Objects allocated
        // in one now are marked, so that this cycle's sweep keeps them.
        GcSpan* head = bucket->partial_head;
        if (head != nullptr && head->birth_epoch != g_alloc_epoch) {
            head->alloc_black = true;
        }
        return head;
    }
    if (!has_pending_sweep()) {
        return bucket->partial_head;
    }
    const uint64_t objects_before = g_live_objects;
    const uint64_t bytes_before = g_bytes_allocated;
    GcSpan* span = sweep_partial_span(bucket, kSweepBatch);
    account_lazy_sweep(objects_before, bytes_before);
    return span;
}

// --- Collection cycle ---

class Pause {
public:
    Pause() : started_(baf_time_monotonic_ns()) {
        baf_thread_detail::stop_world();
        g_cycle.stop_ns += baf_time_monotonic_ns() - started_;
    }
    ~Pause() {
        baf_thread_detail::resume_world();
        g_cycle.pause_ns += baf_time_monotonic_ns() - started_;
    }
    Pause(const Pause&) = delete;
    Pause& operator=(const Pause&) = delete;

private:
    int64_t started_;
};

// Runs in a pause once nothing is left to mark.
void close_cycle_paused() {
    const int64_t started = baf_time_monotonic_ns();
    g_cycle.mark_ns = started - g_cycle.mark_ns; // Held the opening time until now.
    g_cycle.mark_workers = mark_participants();
    close_mark_phase();

    baf_thread_detail::for_each_thread_gc_cache(flush_self_pending);
    baf_thread_detail::for_each_thread_gc_cache(evict_alloc_black_spans);
    sync_fast_alloc();
    snapshot_large_cache_bytes();
#ifdef BAF_GC_VERIFY
    verify_marks();
#endif

    g_last_units = mark_units_done();
    const uint64_t allocated = g_bytes_allocated > g_open_bytes ? g_bytes_allocated - g_open_bytes : 0;
    const uint64_t headroom = g_gc_goal > g_sweep_live_bytes ? g_gc_goal - g_sweep_live_bytes : 1;
    // Leave a quarter more room than this cycle used, and smooth over cycles.
    uint64_t wanted = allocated * 1250 / headroom;
    wanted = wanted < 50 ? 50 : wanted > 700 ? 700 : wanted;
    g_runway_permille = (g_runway_permille + wanted) / 2;

    record_cycle_footprint(g_collections + 1, g_gc_goal);
    const uint64_t committed = committed_heap_bytes();
    g_overhead_bytes = committed > g_bytes_allocated ? committed - g_bytes_allocated : 0;
    if (g_memory_limit != 0 && committed > g_memory_limit) {
        trim_heap_caches();
    }

    const uint64_t objects_before = g_live_objects;
    const uint64_t bytes_before = g_bytes_allocated;
    const bool small = active_span_count() <= kPausedSweepMaxObjects && active_large_count() <= kPausedSweepMaxObjects;
    start_lazy_sweep();
    g_cycle.lazy_sweep_spans = small ? 0 : static_cast<int64_t>(active_span_count());
    g_cycle.lazy_sweep_large_objects = small ? 0 : static_cast<int64_t>(active_large_count());
    if (small) {
        sweep_pending_objects(UINT64_MAX);
    }
    g_reclaimed_objects += objects_before - g_live_objects;
    g_reclaimed_bytes += bytes_before - g_bytes_allocated;
    g_sweep_live_bytes = g_bytes_allocated;
    g_newborn_bytes = allocated;
    set_gc_thresholds(g_bytes_allocated);
    g_cycle.collection = ++g_collections;
    g_cycle.retired_bytes = retired_mapping_bytes();
    g_cycle.sweep_ns = baf_time_monotonic_ns() - started;
}

// With BAF_GC_TRACE=1 in the environment, each completed cycle prints one line
// to stderr with its opening pause, root scan, and total pause.
int8_t g_trace_state = -1; // -1: not read yet
int64_t g_open_pause_ns = 0;

bool trace_enabled() {
    if (g_trace_state >= 0) {
        return g_trace_state == 1;
    }
    char value[16];
    const int64_t len = read_env("BAF_GC_TRACE", value, sizeof(value));
    const bool on = len > 0 && !(len == 1 && value[0] == '0');
    // The environment is read once the program has started. Before that, ask again later.
    if (baf_os_envc() > 0) {
        g_trace_state = on ? 1 : 0;
    }
    return on;
}

void trace_cycle() {
    if (!trace_enabled()) {
        return;
    }
    char buf[256];
    int64_t len = 0;
    const auto str = [&](const char* text) {
        while (*text != '\0' && len < static_cast<int64_t>(sizeof(buf))) {
            buf[len++] = *text++;
        }
    };
    const auto num = [&](uint64_t value) {
        char digits[24];
        int n = 0;
        do {
            digits[n++] = static_cast<char>('0' + value % 10);
            value /= 10;
        } while (value != 0);
        while (n > 0 && len < static_cast<int64_t>(sizeof(buf))) {
            buf[len++] = digits[--n];
        }
    };
    str("gc ");
    num(g_cycle.collection);
    str(" open_pause_us=");
    num(static_cast<uint64_t>(g_open_pause_ns) / 1000);
    str(" stop_us=");
    num(g_cycle.stop_ns / 1000);
    str(" prepare_us=");
    num(g_cycle.prepare_ns / 1000);
    str(" roots_us=");
    num(g_cycle.roots_ns / 1000);
    str(" root_words=");
    num(last_root_words());
    str(" pause_us=");
    num(g_cycle.pause_ns / 1000);
    str(" heap_kib=");
    num(g_open_bytes / 1024);
    str("\n");
    (void)baf_sys_write(2, buf, len);
}

void publish_cycle() {
    g_last_cycle = g_cycle;
    trace_cycle();
}

void open_cycle_locked() {
    bool closed = false;
    g_cycle = {};
    {
        Pause pause;
        const int64_t stopped = baf_time_monotonic_ns();
        sync_fast_alloc();
        baf_thread_detail::for_each_thread_gc_cache(flush_thread_cache_for_gc);
        g_open_bytes = g_bytes_allocated;
        const uint64_t min_runway = g_bytes_allocated / 16 > kMinRunwayBytes ? g_bytes_allocated / 16 : kMinRunwayBytes;
        g_assist_runway = g_gc_goal > g_open_bytes + min_runway ? g_gc_goal - g_open_bytes : min_runway;
        // The heap holds both live objects and garbage. Expect a little more
        // work than last time, and at least half of everything allocated.
        g_expected_units = g_last_units + g_last_units / 4;
        if (g_expected_units < g_live_objects / 2) {
            g_expected_units = g_live_objects / 2;
        }
        const int64_t flushed = baf_time_monotonic_ns();
        g_cycle.prepare_ns = flushed - stopped;

        open_mark_phase();
        scan_roots();
        g_cycle.mark_ns = baf_time_monotonic_ns();
        g_cycle.roots_ns = g_cycle.mark_ns - flushed;
        if (g_mark_in_pause && !kAlwaysConcurrent) {
            (void)drain_mark_queue(MarkMode::Paused, g_cycle.mark_ns + kOpeningDrainNs, UINT64_MAX);
        }
        if (!kAlwaysConcurrent && mark_queue_idle()) {
            close_cycle_paused();
            g_mark_in_pause = true;
            closed = true;
        }
    }
    g_open_pause_ns = static_cast<int64_t>(g_cycle.pause_ns);
    if (closed) {
        publish_cycle();
    } else {
        wake_background_markers();
    }
}

// Collect the last shaded objects. If they lead to more work than the pause
// allows, marking resumes. Each attempt shrinks what the snapshot has left.
void try_close_cycle_locked() {
    bool closed = false;
    {
        Pause pause;
        baf_thread_detail::for_each_thread_gc_cache([](ThreadGcCache* cache) { flush_shade_buffer(&cache->shaded); });
        flush_shade_buffer(&g_main_shaded);
        (void)drain_mark_queue(MarkMode::Paused, baf_time_monotonic_ns() + kClosingDrainNs, UINT64_MAX);
        if (mark_queue_idle()) {
            close_cycle_paused();
            g_mark_in_pause = g_cycle.mark_ns <= kOpeningDrainNs;
            closed = true;
        }
    }
    if (closed) {
        publish_cycle();
    } else {
        wake_background_markers();
    }
}

void advance_cycle_locked(uint64_t incoming_bytes) {
    if (baf_gc_marking != 0) {
        if (mark_queue_idle()) {
            try_close_cycle_locked();
        }
        return;
    }
    const auto due = [incoming_bytes] {
        return g_bytes_allocated + incoming_bytes >= g_gc_threshold;
    };
    if (!due()) {
        return;
    }
    // Finish the last sweep in steps before opening another cycle.
    sweep_batch_locked(kCatchUpSweepBatch);
    if (!has_pending_sweep() && due()) {
        open_cycle_locked();
    }
}

// Trace in proportion to what has been allocated since the cycle opened, so
// allocation cannot outrun marking. Runs outside the heap lock.
void assist_marking() {
    if (__atomic_load_n(&baf_gc_marking, __ATOMIC_RELAXED) == 0) {
        return;
    }
    const uint64_t bytes = __atomic_load_n(&g_bytes_allocated, __ATOMIC_RELAXED);
    const uint64_t grown = bytes > g_open_bytes ? bytes - g_open_bytes : 0;
    const double progress = static_cast<double>(grown) / static_cast<double>(g_assist_runway);
    const uint64_t target = static_cast<uint64_t>(progress * static_cast<double>(g_expected_units));
    const uint64_t done = mark_units_done();
    if (done < target || progress > 1.0) {
        // Past the goal, every allocation slice pays for a full assist.
        const uint64_t units = progress > 1.0 ? UINT64_MAX : target - done;
        (void)drain_mark_queue(MarkMode::Task, baf_time_monotonic_ns() + kAssistSliceNs, units);
    }
}

// Finish any open cycle, then run a whole one so that everything unreachable
// at the call is found. Other tasks keep running.
void collect_and_wait() {
    uint64_t target = 0;
    for (;;) {
        {
            baf_thread_detail::HeapAccess access;
            if (target == 0) {
                target = g_collections + (baf_gc_marking != 0 ? 2 : 1);
            }
            if (baf_gc_marking != 0) {
                if (mark_queue_idle()) {
                    try_close_cycle_locked();
                }
            } else if (g_collections < target) {
                sweep_batch_locked(UINT64_MAX);
                open_cycle_locked();
            }
            if (baf_gc_marking == 0 && g_collections >= target) {
                sweep_batch_locked(UINT64_MAX);
                return;
            }
        }
        (void)drain_mark_queue(MarkMode::Task, baf_time_monotonic_ns() + kForcedSliceNs, UINT64_MAX);
        // Let other tasks and the markers run between slices. The deadline has to
        // be in the future, or this task resumes before the timers are polled.
        if (baf_rt_threaded) {
            baf_thread_detail::task_sleep_ns(kForcedYieldNs);
        }
        (void)baf_sys_detail::syscall(SYS_sched_yield, 0);
    }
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
            __atomic_store_n(&tc->large_cache_bytes, tc->large_cache_bytes - obj->mmap_bytes, __ATOMIC_RELAXED);
            if (zero_payload || type_has_ptrs(desc)) {
                baf_rt_memset(obj + 1, 0, alloc_payload);
            }
            obj->type = desc;
            obj->elem_count = elem_count;
            obj->payload_bytes = total_bytes;
            obj->marked = 0;
            obj->birth_epoch = g_alloc_epoch;
            publish_large_object(obj);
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

    assist_marking();
    LargeObj* obj = nullptr;
    ThreadGcCache* tc = nullptr;
    {
        baf_thread_detail::HeapAccess access;
        tc = baf_rt_threaded ? baf_thread_detail::current_gc_cache() : nullptr;
        if (tc != nullptr) {
            flush_self_pending(tc);
        }
        sync_fast_alloc();
        sweep_batch_locked(kSweepBatch);

        advance_cycle_locked(alloc_payload);

        if (pages >= 1 && pages <= kMaxLargeCachePages && g_large_cache_bins[pages] != nullptr) {
            obj = g_large_cache_bins[pages];
            g_large_cache_bins[pages] = obj->next;
            g_large_cache_bytes -= obj->mmap_bytes;
            if (tc != nullptr && pages <= kMaxThreadLargeCachePages) {
                uint64_t cache_bytes = tc->large_cache_bytes;
                for (int n = 0; n < 8 && g_large_cache_bins[pages] != nullptr; ++n) {
                    LargeObj* extra = g_large_cache_bins[pages];
                    if (cache_bytes + extra->mmap_bytes > kMaxThreadLargeCacheBytes) {
                        break;
                    }
                    g_large_cache_bins[pages] = extra->next;
                    g_large_cache_bytes -= extra->mmap_bytes;
                    extra->next = tc->large_cache_bins[pages];
                    tc->large_cache_bins[pages] = extra;
                    cache_bytes += extra->mmap_bytes;
                }
                __atomic_store_n(&tc->large_cache_bytes, cache_bytes, __ATOMIC_RELAXED);
            }
        }
        if (tc != nullptr) {
            tc->budget_bytes = compute_thread_budget();
        }
    }

    // Reclaim at least as much mapped space as this slow allocation requests.
    release_retired_mappings(mmap_bytes > kRetiredMappingBatchBytes ? mmap_bytes : kRetiredMappingBatchBytes);
    if (obj == nullptr) {
        obj = static_cast<LargeObj*>(baf_sys_mmap(mmap_bytes));
        if (obj == nullptr && release_retired_mappings(UINT64_MAX)) {
            obj = static_cast<LargeObj*>(baf_sys_mmap(mmap_bytes));
        }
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
    obj->birth_epoch = g_alloc_epoch;
    publish_large_object(obj);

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
        ++g_large_count;
        g_large_mapped_bytes += obj->mmap_bytes;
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
        slot = slot_index(s, reinterpret_cast<uintptr_t>(slot_ptr));
        if (s->has_ptrs) {
            zero_fast(slot_ptr, sizeof(SmallArrHdr) + total_bytes);
        } else if (zero_payload) {
            zero_fast(slot_ptr, total_bytes);
        } else {
            *static_cast<void**>(slot_ptr) = nullptr; // The free-list link.
        }
    } else {
        slot = s->free_cursor++;
        slot_ptr = reinterpret_cast<void*>(slot_address(s, slot));
        if (zero_payload && !s->has_ptrs) {
            zero_fast(slot_ptr, total_bytes);
        }
    }
    note_allocated(s, slot);
    ++s->live_count;
    if (!s->has_ptrs) {
        return slot_ptr;
    }
    auto* ah = static_cast<SmallArrHdr*>(slot_ptr);
    ah->type = elem_desc;
    ah->elem_count = elem_count;
    return ah + 1;
}

void* alloc_array_impl(const BafTypeDesc* elem_desc, int64_t count, bool zero_payload) {
    if (count < 0) {
        panic_gc("panic: negative array allocation count ", count, true);
    }
    const uint64_t elem_count = static_cast<uint64_t>(count);
    const uint64_t elem_size = (elem_desc != nullptr) ? elem_desc->size : 0;
    const uint64_t total_bytes = elem_size * elem_count;

    const bool has_ptrs = type_has_ptrs(elem_desc);
    const uint64_t slot_need = array_header_bytes(has_ptrs) + (total_bytes > 0 ? total_bytes : 1);
    if (baf_rt_threaded && slot_need <= kMaxSmallSingleBytes) {
        ThreadGcCache* tc = baf_thread_detail::current_gc_cache();
        if (__builtin_expect(!baf_thread_detail::stop_requested() && tc->pending_bytes < tc->budget_bytes, 1)) {
            const uint8_t cls = baf_size_classes::class_of(slot_need);
            GcSpan*& cached_span = has_ptrs ? tc->scan_arr_spans[cls] : tc->noscan_arr_spans[cls];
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
    if (slot_need > kMaxSmallSingleBytes) {
        return alloc_large_object_unlocked(elem_desc, elem_count, total_bytes, alloc_payload, zero_payload);
    }

    release_retired_mappings();
    assist_marking();
    baf_thread_detail::HeapAccess access;
    ThreadGcCache* tc = baf_rt_threaded ? baf_thread_detail::current_gc_cache() : nullptr;
    if (tc != nullptr) {
        flush_self_pending(tc);
    }
    sync_fast_alloc();
    sweep_batch_locked(kSweepBatch);

    advance_cycle_locked(alloc_payload);

    SpanBucket* b = get_array_bucket(elem_desc, total_bytes);
    GcSpan* s = nullptr;
    if (tc != nullptr) {
        GcSpan*& cached_span = !b->has_ptrs
                                   ? tc->noscan_arr_spans[b->size_class]
                                   : tc->scan_arr_spans[b->size_class];
        if (cached_span != nullptr && span_has_free(cached_span)) {
            s = cached_span;
        } else {
            cached_span = nullptr;
        }
    }
    if (s == nullptr) {
        s = allocation_span(b);
        if (s == nullptr) {
            s = create_span_for_bucket(b);
        }
    }
    void* res = alloc_small_array_from_span(s, elem_desc, elem_count, total_bytes, zero_payload);
    ++g_live_objects;
    g_bytes_allocated += s->slot_size;

    if (tc != nullptr) {
        unlink_partial_span(s);
        GcSpan*& cached_span = !b->has_ptrs
                                   ? tc->noscan_arr_spans[b->size_class]
                                   : tc->scan_arr_spans[b->size_class];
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

ShadeBuffer* current_shade_buffer() {
    return baf_rt_threaded ? &baf_thread_detail::current_gc_cache()->shaded : &g_main_shaded;
}

bool assist_sweep() {
    if (!has_pending_sweep()) {
        return false;
    }
    baf_thread_detail::HeapAccess access;
    sweep_batch_locked(kSweepBatch);
    return true;
}

} // namespace baf_gc_detail

extern "C" {

BafGcFastAlloc baf_gc_fast = {nullptr, nullptr, nullptr};
BafGcFrame* baf_gc_top = nullptr;

void baf_rt_init(void) {
    baf_gc_top = nullptr;
    g_gc_threshold = kMinThresholdBytes;
    g_sweep_live_bytes = 0;
    g_fast_span = nullptr;
    baf_gc_fast = {nullptr, nullptr, nullptr};
    baf_thread_detail::install_main_overflow_handler();
}

void baf_rt_shutdown(void) {
    if (footprint_report_enabled()) {
        // Collect first so that what remains allocated is live.
        stop_cycle_footprints();
        baf_gc_collect();
        BafGcFootprint at_exit;
        baf_gc_footprint(&at_exit);
        at_exit.classified = 1;
        report_footprint_at_exit(at_exit);
    }
    shutdown_marking();
    {
        baf_thread_detail::HeapAccess access;
        sync_fast_alloc();
        sweep_batch_locked(UINT64_MAX);
        baf_thread_detail::for_each_thread_gc_cache(flush_thread_cache);
    }
    shutdown_task_resources();
    release_retired_mappings(UINT64_MAX);

    shutdown_spans();

    LargeObj* obj = g_large_objects;
    while (obj != nullptr) {
        LargeObj* next = obj->next;
        baf_sys_munmap(obj, obj->mmap_bytes);
        obj = next;
    }
    g_large_objects = nullptr;
    g_large_count = 0;
    g_large_mapped_bytes = 0;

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
    reset_sweep();

    g_live_objects = 0;
    g_bytes_allocated = 0;
    g_reclaimed_objects = 0;
    g_reclaimed_bytes = 0;
    g_collections = 0;
    g_last_cycle = {};
    g_cycle = {};
    g_last_units = 0;
    g_mark_in_pause = true;
    g_main_shaded.count = 0;
    g_gc_goal = kMinThresholdBytes;
    g_gc_threshold = kMinThresholdBytes;
    g_overhead_bytes = 0;
    baf_gc_top = nullptr;
}

void* baf_gc_alloc_slow(const BafTypeDesc* desc) {
    const uint64_t total_bytes = (desc != nullptr) ? desc->size : 0;
    const uint64_t alloc_payload = (total_bytes > 0) ? total_bytes : 1;
    if (total_bytes > kMaxSmallSingleBytes) {
        return alloc_large_object_unlocked(desc, 1, total_bytes, alloc_payload, true);
    }

    release_retired_mappings();
    assist_marking();
    baf_thread_detail::HeapAccess access;
    ThreadGcCache* tc = baf_rt_threaded ? baf_thread_detail::current_gc_cache() : nullptr;
    if (tc != nullptr) {
        flush_self_pending(tc);
    }
    sync_fast_alloc();
    sweep_batch_locked(kSweepBatch);

    advance_cycle_locked(alloc_payload);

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
        s = allocation_span(b);
        if (s == nullptr) {
            s = create_span_for_bucket(b);
        }
    }

    void* ptr = nullptr;
    if (s->free_list != nullptr) {
        ptr = s->free_list;
        s->free_list = *reinterpret_cast<void**>(ptr);
        const uint32_t slot = slot_index(s, reinterpret_cast<uintptr_t>(ptr));
        note_allocated(s, slot);
        ++s->live_count;
        zero_fast(ptr, total_bytes);
    } else {
        const uint16_t slot = s->free_cursor++;
        ptr = reinterpret_cast<void*>(slot_address(s, slot));
        note_allocated(s, slot);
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
    } else if (desc != nullptr && (baf_gc_marking != 0 || g_bytes_allocated + alloc_payload < g_gc_threshold)) {
        const uint64_t span_rem = static_cast<uint64_t>(s->capacity - s->free_cursor);
        const uint64_t budget_rem = baf_gc_marking != 0
            ? span_rem : (g_gc_threshold - g_bytes_allocated - 1) / alloc_payload;
        const uint64_t arm_slots = (span_rem < budget_rem) ? span_rem : budget_rem;
        if (arm_slots > 0) {
            g_fast_span = s;
            g_fast_start_cursor = s->free_cursor;
            g_fast_slot_size = s->slot_size;
            g_fast_payload_bytes = s->payload_bytes;
            baf_gc_fast.desc = desc;
            baf_gc_fast.cur = reinterpret_cast<uint8_t*>(slot_address(s, s->free_cursor));
            baf_gc_fast.end = baf_gc_fast.cur + arm_slots * s->slot_size;
        }
    }

    return ptr;
}

int64_t baf_gc_slot_bytes(int64_t bytes) {
    if (bytes > static_cast<int64_t>(kMaxSmallSingleBytes)) {
        return bytes;
    }
    return baf_size_classes::slot_size_for(bytes > 0 ? static_cast<uint64_t>(bytes) : 1);
}

void* baf_gc_alloc_array(const BafTypeDesc* elem_desc, int64_t count) {
    return alloc_array_impl(elem_desc, count, true);
}

void* baf_gc_alloc_array_uninit(const BafTypeDesc* elem_desc, int64_t count) {
    return alloc_array_impl(elem_desc, count, type_has_ptrs(elem_desc));
}

void baf_gc_collect(void) {
    collect_and_wait();
    release_retired_mappings(UINT64_MAX);
}

int64_t baf_gc_live_objects(void) {
    baf_thread_detail::HeapAccess access;
    sweep_batch_locked(UINT64_MAX);
    sync_fast_alloc();
    uint64_t extra_objs = 0;
    uint64_t extra_bytes = 0;
    baf_thread_detail::sum_thread_gc_pending(&extra_objs, &extra_bytes);
    return static_cast<int64_t>(g_live_objects + extra_objs);
}

int64_t baf_gc_bytes_allocated(void) {
    baf_thread_detail::HeapAccess access;
    sweep_batch_locked(UINT64_MAX);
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
    *allocs_out = g_live_objects + g_reclaimed_objects + pending_objects;
    *bytes_out = g_bytes_allocated + g_reclaimed_bytes + pending_bytes;
    baf_thread_detail::resume_world();
}

namespace {

void apply_settings_locked(int64_t goal_percent, uint64_t memory_limit) {
    g_goal_percent = goal_percent;
    g_memory_limit = memory_limit;
    if (baf_gc_marking == 0 && !has_pending_sweep()) {
        set_gc_thresholds(g_sweep_live_bytes);
    }
}

} // namespace

void baf_gc_configure(int64_t goal_percent, int64_t memory_limit) {
    int64_t goal = goal_percent >= kGoalOff ? goal_percent : kDefaultGoalPercent;
    uint64_t limit = memory_limit > 0 ? static_cast<uint64_t>(memory_limit) : 0;
    char value[64];
    if (read_env("BAF_GC_GOAL", value, sizeof(value)) >= 0) {
        if (!parse_goal_percent(value, &goal)) {
            warn_setting("BAF_GC_GOAL", value);
        }
    }
    if (read_env("BAF_MEMORY_LIMIT", value, sizeof(value)) >= 0) {
        if (!parse_byte_size(value, &limit)) {
            warn_setting("BAF_MEMORY_LIMIT", value);
        }
    }
    baf_thread_detail::HeapAccess access;
    apply_settings_locked(goal, limit);
}

int64_t baf_gc_set_goal_percent(int64_t percent) {
    baf_thread_detail::HeapAccess access;
    const int64_t previous = g_goal_percent;
    apply_settings_locked(percent < 0 ? kGoalOff : percent, g_memory_limit);
    return previous;
}

int64_t baf_gc_set_memory_limit(int64_t bytes) {
    baf_thread_detail::HeapAccess access;
    const int64_t previous = static_cast<int64_t>(g_memory_limit);
    apply_settings_locked(g_goal_percent, bytes > 0 ? static_cast<uint64_t>(bytes) : 0);
    return previous;
}

void baf_gc_footprint(BafGcFootprint* out) {
    baf_thread_detail::HeapAccess access;
    sweep_batch_locked(UINT64_MAX);
    baf_thread_detail::stop_world();
    sync_fast_alloc();
    baf_thread_detail::for_each_thread_gc_cache(flush_self_pending);
    snapshot_large_cache_bytes();
    collect_footprint(out, false);
    out->collection = g_collections;
    out->heap_goal_bytes = g_gc_goal;
    baf_thread_detail::resume_world();
}

int64_t baf_gc_collections(void) {
    baf_thread_detail::HeapAccess access;
    return static_cast<int64_t>(g_collections);
}

void baf_gc_last_cycle(BafGcCycleStats* out) {
    baf_thread_detail::HeapAccess access;
    *out = g_last_cycle;
}

void baf_gc_set_threshold(int64_t bytes) {
    baf_thread_detail::HeapAccess access;
    sweep_batch_locked(UINT64_MAX);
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
