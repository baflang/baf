#include "gc_mark.hpp"
#include "sys_internal.hpp"
#include "thread_internal.hpp"

#include <linux/sched.h>
#include <sys/syscall.h>
#include <time.h>

extern "C" {
alignas(64) int32_t baf_gc_marking = 0;
}

namespace baf_gc_detail {

uint64_t g_alloc_epoch = 0;

namespace {

using baf_thread_detail::Lock;
using baf_thread_detail::Mutex;

constexpr uint32_t kMarkLocalCap = 2 * kMarkChunkCap;
// Bounds how long one step can hold off a pause request.
constexpr uint64_t kRangeSlots = 1024;
constexpr uint32_t kPollItems = 64;
constexpr uint32_t kMaxMarkers = 64;
constexpr uint64_t kMarkerStackBytes = 64 * 1024;
constexpr uint64_t kMarkerGuardBytes = 4 * 1024;
constexpr int64_t kMarkerSliceNs = 1000 * 1000;

enum class ChunkKind : uint8_t {
    Items,
    Array, // Elements [begin, end) of the object in items[0].
    Map,   // Slots [begin, end) of `table`.
};

struct MarkChunk {
    MarkChunk* next;
    uint64_t begin;
    uint64_t end;
    BafMapTable table;
    uint32_t count;
    ChunkKind kind;
    MarkItem items[kMarkChunkCap];
};

struct MarkSlab {
    MarkSlab* next;
    uint64_t bytes;
};

struct DeferredFree {
    DeferredFree* next;
    void* ptr;
};

Mutex queue_mutex;
MarkChunk* queue_head = nullptr;
MarkChunk* chunk_free = nullptr;
MarkSlab* chunk_slabs = nullptr;
uint32_t queue_holders = 0; // Threads tracing work they took from the queue.

alignas(64) uint64_t units_done = 0;
alignas(64) int32_t hungry = 0;
uint32_t participants = 0;

Mutex deferred_mutex;
DeferredFree* deferred_head = nullptr;

struct Marker {
    baf_thread_detail::WorkerHeader tls; // First: the thread pointer refers to it.
    void* stack;
    int32_t tid;
    uint32_t index;
    uint64_t last_epoch;
};

Marker markers[kMaxMarkers] = {};
uint32_t marker_count = 0;
alignas(64) int32_t marker_signal = 0;
alignas(64) int32_t markers_waiting = 0;
bool markers_stopping = false;

// --- Work queue ---

MarkChunk* alloc_chunk_locked() {
    if (chunk_free == nullptr) {
        constexpr uint64_t kSlabBytes = 64 * 1024;
        auto* raw = static_cast<uint8_t*>(baf_sys_mmap(kSlabBytes));
        if (raw == nullptr) {
            panic_gc("panic: out of memory allocating GC mark chunks", 0, false);
        }
        auto* slab = reinterpret_cast<MarkSlab*>(raw);
        slab->next = chunk_slabs;
        slab->bytes = kSlabBytes;
        chunk_slabs = slab;
        constexpr uint64_t kHeader = (sizeof(MarkSlab) + 15) & ~uint64_t(15);
        constexpr uint64_t kStride = (sizeof(MarkChunk) + 15) & ~uint64_t(15);
        for (uint64_t off = kHeader; off + kStride <= kSlabBytes; off += kStride) {
            auto* chunk = reinterpret_cast<MarkChunk*>(raw + off);
            chunk->next = chunk_free;
            chunk_free = chunk;
        }
    }
    MarkChunk* chunk = chunk_free;
    chunk_free = chunk->next;
    chunk->kind = ChunkKind::Items;
    chunk->count = 0;
    return chunk;
}

void push_chunk_locked(MarkChunk* chunk) {
    chunk->next = queue_head;
    queue_head = chunk;
}

void wake_waiting_marker() {
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (__atomic_load_n(&markers_waiting, __ATOMIC_RELAXED) > 0) {
        __atomic_add_fetch(&marker_signal, 1, __ATOMIC_SEQ_CST);
        baf_thread_detail::futex_wake(&marker_signal, 1);
    }
}

void push_items(const MarkItem* items, uint32_t count) {
    if (count == 0) {
        return;
    }
    {
        Lock lock(queue_mutex);
        while (count > 0) {
            MarkChunk* chunk = alloc_chunk_locked();
            const uint32_t n = count < kMarkChunkCap ? count : kMarkChunkCap;
            for (uint32_t i = 0; i < n; ++i) {
                chunk->items[i] = items[i];
            }
            chunk->count = n;
            push_chunk_locked(chunk);
            items += n;
            count -= n;
        }
    }
    wake_waiting_marker();
}

// --- Object lookup ---

inline void* load_slot(const void* slot) {
    return __atomic_load_n(static_cast<void* const*>(slot), __ATOMIC_RELAXED);
}

inline bool claim_slot(GcSpan* span, uint32_t slot) {
    const uint64_t mask = 1ULL << (slot & 63);
    uint64_t* word = &span->mark_bits[slot >> 6];
    if ((__atomic_load_n(word, __ATOMIC_RELAXED) & mask) != 0) {
        return false;
    }
    return (__atomic_fetch_or(word, mask, __ATOMIC_RELAXED) & mask) == 0;
}

// No masked address equals this, unlike null, which small integers mask to.
inline GcSpan* no_span() {
    return reinterpret_cast<GcSpan*>(uintptr_t{1});
}

// Mark the object containing `ptr` and pass it to `push` if it holds references.
// Accepts any word: addresses outside the heap and stale values are ignored.
template <typename PushFn>
inline void mark_pointer(void* ptr, GcSpan*& last_span, PushFn&& push) {
    if (ptr == nullptr) {
        return;
    }
    const uintptr_t addr = reinterpret_cast<uintptr_t>(ptr);
    GcSpan* span = last_span;
    if ((addr & kSpanMask) != reinterpret_cast<uintptr_t>(span)) {
        const uintptr_t entry = find_page(addr);
        if (entry == 0) {
            return;
        }
        if ((entry & kLargeEntryTag) != 0) {
            auto* obj = reinterpret_cast<LargeObj*>(entry & ~kLargeEntryTag);
            const uintptr_t start = reinterpret_cast<uintptr_t>(obj + 1);
            const uint64_t bytes = obj->payload_bytes > 0 ? obj->payload_bytes : 1;
            if (obj->birth_epoch == g_alloc_epoch || addr < start || addr - start >= bytes ||
                __atomic_load_n(&obj->marked, __ATOMIC_RELAXED) != 0 ||
                __atomic_exchange_n(&obj->marked, 1ULL, __ATOMIC_RELAXED) != 0) {
                return;
            }
            if (type_has_ptrs(obj->type)) {
                push(MarkItem{obj, 0, 1});
            }
            return;
        }
        span = reinterpret_cast<GcSpan*>(entry);
        if (span->birth_epoch == g_alloc_epoch) {
            return;
        }
        last_span = span;
    }

    if (addr < span->data_base) {
        return;
    }
    const uint32_t slot = static_cast<uint32_t>((addr - span->data_base) >> span->slot_shift);
    if (slot >= span->free_cursor || ((span->alloc_bits[slot >> 6] >> (slot & 63)) & 1ULL) == 0) {
        return;
    }
    const uintptr_t slot_addr = span->data_base + (static_cast<uintptr_t>(slot) << span->slot_shift);
    const uint64_t offset = addr - slot_addr;
    if (!span->is_array_span) {
        if (offset >= (span->payload_bytes > 0 ? span->payload_bytes : 1) || !claim_slot(span, slot)) {
            return;
        }
        if (span->has_ptrs) {
            push(MarkItem{span, slot, 0});
        }
        return;
    }
    if (offset < sizeof(SmallArrHdr)) {
        return;
    }
    if (!span->has_ptrs) {
        (void)claim_slot(span, slot);
        return;
    }
    const auto* header = reinterpret_cast<const SmallArrHdr*>(slot_addr);
    const uint64_t payload = header->type != nullptr ? header->type->size * header->elem_count : 0;
    if (offset >= sizeof(SmallArrHdr) + (payload > 0 ? payload : 1) || !claim_slot(span, slot)) {
        return;
    }
    if (type_has_ptrs(header->type) && header->elem_count > 0) {
        push(MarkItem{span, slot, 0});
    }
}

// --- Tracing ---

class Tracer {
public:
    explicit Tracer(MarkMode mode) : mode_(mode) {}

    uint64_t run(int64_t deadline_ns, uint64_t max_units) {
        uint64_t total = 0;
        for (;;) {
            if (top_ == 0 && !take_chunk()) {
                break;
            }
            for (uint32_t i = 0; i < kPollItems && top_ > 0; ++i) {
                trace(local_[--top_]);
            }
            if (units_ < kPollItems) {
                continue;
            }
            total += publish_units();
            if (top_ > 1 && __atomic_load_n(&hungry, __ATOMIC_RELAXED) > 0) {
                donate();
            }
            if (total >= max_units || should_stop(deadline_ns)) {
                break;
            }
        }
        total += publish_units();
        push_items(local_, top_);
        top_ = 0;
        if (holding_) {
            Lock lock(queue_mutex);
            --queue_holders;
            holding_ = false;
        }
        return total;
    }

private:
    bool should_stop(int64_t deadline_ns) const {
        if (mode_ == MarkMode::Task && baf_thread_detail::stop_requested()) {
            return true;
        }
        if (mode_ == MarkMode::Background && __atomic_load_n(&markers_stopping, __ATOMIC_RELAXED)) {
            return true;
        }
        return deadline_ns != 0 && baf_time_monotonic_ns() >= deadline_ns;
    }

    void push(MarkItem item) {
        if (top_ == kMarkLocalCap) {
            donate();
        }
        local_[top_++] = item;
    }

    // Give away the oldest half, which tends to root the largest subgraphs.
    void donate() {
        const uint32_t n = top_ / 2;
        push_items(local_, n);
        for (uint32_t i = n; i < top_; ++i) {
            local_[i - n] = local_[i];
        }
        top_ -= n;
    }

    uint64_t publish_units() {
        const uint64_t units = units_;
        units_ = 0;
        __atomic_fetch_add(&units_done, units, __ATOMIC_RELAXED);
        return units;
    }

    // Take work from the queue and count this thread as a holder until it
    // finds the queue empty. Marking is complete once nobody holds any work.
    bool take_chunk() {
        MarkItem owner{};
        BafMapTable table;
        uint64_t begin = 0;
        uint64_t end = 0;
        ChunkKind kind;
        {
            Lock lock(queue_mutex);
            MarkChunk* chunk = queue_head;
            if (chunk == nullptr) {
                if (holding_) {
                    --queue_holders;
                    holding_ = false;
                }
                return false;
            }
            if (!holding_) {
                ++queue_holders;
                holding_ = true;
                // A new mark phase may have opened since the last chunk.
                last_span_ = no_span();
            }
            kind = chunk->kind;
            bool exhausted = true;
            if (kind == ChunkKind::Items) {
                top_ = chunk->count;
                for (uint32_t i = 0; i < top_; ++i) {
                    local_[i] = chunk->items[i];
                }
            } else {
                // Carve a range off the front and leave the rest for anyone.
                owner = chunk->items[0];
                table = chunk->table;
                begin = chunk->begin;
                end = chunk->end;
                if (end - begin > chunk->count) {
                    end = begin + chunk->count;
                    chunk->begin = end;
                    exhausted = false;
                }
            }
            if (exhausted) {
                queue_head = chunk->next;
                chunk->next = chunk_free;
                chunk_free = chunk;
            }
        }
        if (kind == ChunkKind::Array) {
            auto* obj = static_cast<LargeObj*>(owner.owner);
            trace_elements(obj->type, reinterpret_cast<uint8_t*>(obj + 1), begin, end);
        } else if (kind == ChunkKind::Map) {
            trace_map(table, begin, end);
        }
        return true;
    }

    void queue_range(ChunkKind kind, MarkItem owner, const BafMapTable* table, uint64_t end, uint64_t step) {
        {
            Lock lock(queue_mutex);
            MarkChunk* chunk = alloc_chunk_locked();
            chunk->kind = kind;
            chunk->items[0] = owner;
            if (table != nullptr) {
                chunk->table = *table;
            }
            chunk->begin = 0;
            chunk->end = end;
            chunk->count = static_cast<uint32_t>(step);
            push_chunk_locked(chunk);
        }
        wake_waiting_marker();
    }

    void mark(void* ptr) {
        mark_pointer(ptr, last_span_, [this](MarkItem item) { push(item); });
    }

    static void mark_cb(void* ptr, void* self) {
        static_cast<Tracer*>(self)->mark(ptr);
    }

    void trace_map(const BafMapTable& table, uint64_t begin, uint64_t end) {
        units_ += 1 + (end - begin) / 8;
        baf_map_trace_range(&table, begin, end, mark_cb, this);
    }

    void trace_object(const BafTypeDesc* desc, uint8_t* payload) {
        if (desc->trace_fn == baf_map_gc_trace) {
            BafMapTable table;
            baf_map_read_table(payload, &table);
            if (table.states == nullptr) {
                return;
            }
            if (table.cap > kRangeSlots) {
                queue_range(ChunkKind::Map, MarkItem{}, &table, table.cap, kRangeSlots);
            } else {
                trace_map(table, 0, table.cap);
            }
            return;
        }
        desc->trace_fn(payload, mark_cb, this);
    }

    void trace_elements(const BafTypeDesc* desc, uint8_t* payload, uint64_t begin, uint64_t end) {
        units_ += ((end - begin) * desc->ptr_count) / 8;
        for (uint64_t e = begin; e < end; ++e) {
            const uint8_t* elem = payload + e * desc->size;
            for (uint64_t i = 0; i < desc->ptr_count; ++i) {
                mark(load_slot(elem + desc->ptr_offsets[i]));
            }
        }
    }

    void trace(MarkItem item) {
        ++units_;
        if (item.is_large != 0) {
            auto* obj = static_cast<LargeObj*>(item.owner);
            auto* payload = reinterpret_cast<uint8_t*>(obj + 1);
            const BafTypeDesc* desc = obj->type;
            if (desc->trace_fn != nullptr) {
                trace_object(desc, payload);
                return;
            }
            const uint64_t step = desc->ptr_count < kRangeSlots ? kRangeSlots / desc->ptr_count : 1;
            if (obj->elem_count > step) {
                queue_range(ChunkKind::Array, item, nullptr, obj->elem_count, step);
            } else {
                trace_elements(desc, payload, 0, obj->elem_count);
            }
            return;
        }

        auto* span = static_cast<GcSpan*>(item.owner);
        auto* slot = reinterpret_cast<uint8_t*>(span->data_base + (static_cast<uintptr_t>(item.slot) << span->slot_shift));
        if (span->single_ptr_offset >= 0) {
            mark(load_slot(slot + span->single_ptr_offset));
        } else if (span->has_pointer_pair) {
            mark(load_slot(slot));
            mark(load_slot(slot + sizeof(void*)));
        } else {
            const BafTypeDesc* desc = span->type;
            uint64_t count = 1;
            if (span->is_array_span) {
                const auto* header = reinterpret_cast<const SmallArrHdr*>(slot);
                desc = header->type;
                count = header->elem_count;
                slot += sizeof(SmallArrHdr);
            }
            if (desc->trace_fn != nullptr) {
                trace_object(desc, slot);
            } else {
                trace_elements(desc, slot, 0, count);
            }
        }
    }

    MarkMode mode_;
    bool holding_ = false;
    uint32_t top_ = 0;
    uint64_t units_ = 0;
    GcSpan* last_span_ = no_span();
    MarkItem local_[kMarkLocalCap];
};


// --- Background threads ---

// Use a quarter of the CPUs, plus any that tasks leave idle.
uint32_t marker_limit() {
    static uint32_t cpus = 0;
    uint32_t n = __atomic_load_n(&cpus, __ATOMIC_RELAXED);
    if (n == 0) {
        n = baf_thread_detail::cpu_count();
        if (n > kMaxMarkers) {
            n = kMaxMarkers;
        }
        __atomic_store_n(&cpus, n, __ATOMIC_RELAXED);
    }
    const uint32_t running = baf_thread_detail::running_workers();
    const uint32_t share = n / 4 > 0 ? n / 4 : 1;
    return n > running + share ? n - running : share;
}

void nap() {
    struct timespec request{0, kMarkerSliceNs};
    (void)baf_sys_detail::syscall(SYS_nanosleep, reinterpret_cast<uint64_t>(&request), 0);
}

void run_marker(Marker* self) {
    auto stopping = [] { return __atomic_load_n(&markers_stopping, __ATOMIC_ACQUIRE); };
    while (!stopping()) {
        const int32_t signal = __atomic_load_n(&marker_signal, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&baf_gc_marking, __ATOMIC_ACQUIRE) != 0 && self->index >= marker_limit()) {
            nap();
            continue;
        }
        const uint64_t done = drain_mark_queue(MarkMode::Background, baf_time_monotonic_ns() + kMarkerSliceNs, UINT64_MAX);
        if (done != 0) {
            if (self->last_epoch != g_alloc_epoch) {
                self->last_epoch = g_alloc_epoch;
                __atomic_fetch_add(&participants, 1, __ATOMIC_RELAXED);
            }
            continue;
        }
        __atomic_add_fetch(&hungry, 1, __ATOMIC_RELAXED);
        for (int i = 0; i < 256 && __atomic_load_n(&queue_head, __ATOMIC_RELAXED) == nullptr; ++i) {
            baf_thread_detail::cpu_relax();
        }
        // Announce the wait before the last look, so a push cannot be missed.
        __atomic_add_fetch(&markers_waiting, 1, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&queue_head, __ATOMIC_SEQ_CST) == nullptr && !stopping()) {
            baf_thread_detail::futex_wait(&marker_signal, signal);
        }
        __atomic_sub_fetch(&markers_waiting, 1, __ATOMIC_SEQ_CST);
        __atomic_sub_fetch(&hungry, 1, __ATOMIC_RELAXED);
    }
}

void marker_entry() {
    run_marker(reinterpret_cast<Marker*>(baf_thread_detail::current_worker_header()));
    baf_thread_detail::exit_thread();
}

void start_markers(uint32_t count) {
    constexpr uint64_t kFlags = CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD |
                                CLONE_SYSVSEM | CLONE_SETTLS | CLONE_PARENT_SETTID | CLONE_CHILD_CLEARTID;
    constexpr uint64_t kMapping = kMarkerStackBytes + kMarkerGuardBytes;
    while (marker_count < count) {
        Marker* marker = &markers[marker_count];
        *marker = Marker{};
        marker->tls.self = &marker->tls;
        marker->index = marker_count;
        marker->stack = baf_thread_detail::map_stack(kMapping, kMarkerGuardBytes);
        if (marker->stack == nullptr) {
            return; // Tasks still mark by assisting.
        }
        const int64_t rc = baf_thread_detail::clone_thread(
            kFlags, static_cast<uint8_t*>(marker->stack) + kMapping, &marker->tid, marker, marker_entry);
        if (rc < 0) {
            baf_sys_munmap(marker->stack, kMapping);
            return;
        }
        ++marker_count;
    }
}

} // namespace

void open_mark_phase() {
    ++g_alloc_epoch;
    __atomic_store_n(&units_done, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&participants, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&baf_gc_marking, 1, __ATOMIC_SEQ_CST);
}

void scan_roots() {
    struct RootScan {
        GcSpan* last_span;
        ShadeBuffer found;
    } scan{no_span(), {}};
    const auto visit = [](void* ptr, void* raw) {
        auto* ctx = static_cast<RootScan*>(raw);
        mark_pointer(ptr, ctx->last_span, [ctx](MarkItem item) {
            ctx->found.items[ctx->found.count++] = item;
            // Small batches spread the roots across markers.
            if (ctx->found.count == 16) {
                flush_shade_buffer(&ctx->found);
            }
        });
    };
    for (BafGcFrame* frame = baf_gc_top; frame != nullptr; frame = frame->prev) {
        for (uint64_t i = 0; i < frame->root_count; ++i) {
            visit(frame->roots[i], &scan);
        }
    }
    mark_task_roots(visit, &scan);
    flush_shade_buffer(&scan.found);
}

uint64_t drain_mark_queue(MarkMode mode, int64_t deadline_ns, uint64_t max_units) {
    return Tracer(mode).run(deadline_ns, max_units);
}

bool mark_queue_idle() {
    Lock lock(queue_mutex);
    return queue_head == nullptr && queue_holders == 0;
}

uint64_t mark_units_done() {
    return __atomic_load_n(&units_done, __ATOMIC_RELAXED);
}

uint32_t mark_participants() {
    const uint32_t n = __atomic_load_n(&participants, __ATOMIC_RELAXED);
    return n != 0 ? n : 1;
}

void flush_shade_buffer(ShadeBuffer* buffer) {
    push_items(buffer->items, buffer->count);
    buffer->count = 0;
}

void close_mark_phase() {
    __atomic_store_n(&baf_gc_marking, 0, __ATOMIC_SEQ_CST);
}

void defer_free_until_marked(void* ptr) {
    auto* node = static_cast<DeferredFree*>(baf_os_alloc(sizeof(DeferredFree)));
    if (node == nullptr) {
        panic_gc("panic: out of memory deferring a GC release", 0, false);
    }
    Lock lock(deferred_mutex);
    *node = DeferredFree{deferred_head, ptr};
    deferred_head = node;
}

void release_deferred_frees() {
    DeferredFree* node;
    {
        Lock lock(deferred_mutex);
        node = deferred_head;
        deferred_head = nullptr;
    }
    while (node != nullptr) {
        DeferredFree* next = node->next;
        baf_os_free(node->ptr);
        baf_os_free(node);
        node = next;
    }
}

void wake_background_markers() {
    start_markers(marker_limit());
    __atomic_add_fetch(&marker_signal, 1, __ATOMIC_SEQ_CST);
    baf_thread_detail::futex_wake(&marker_signal, INT32_MAX);
}

#ifdef BAF_GC_VERIFY
namespace {

struct Verifier {
    MarkItem* stack = nullptr;
    uint64_t cap = 0;
    uint64_t top = 0;
    const BafTypeDesc* holder = nullptr; // Object being traced, or null for roots.
    bool holder_is_new = false;

    [[noreturn]] void fail(const char* what, const BafTypeDesc* type) {
        const auto print = [](const char* text) {
            int64_t len = 0;
            while (text[len] != '\0') {
                ++len;
            }
            (void)baf_sys_write(2, text, len);
        };
        print("GC verify: unmarked ");
        print(what);
        print(" of type ");
        print(type != nullptr && type->name != nullptr ? type->name : "?");
        print(" referenced from ");
        print(holder == nullptr ? "a root" : holder_is_new ? "new object " : "old object ");
        print(holder != nullptr && holder->name != nullptr ? holder->name : "");
        print("\n");
        panic_gc("panic: GC missed a reachable object", 0, false);
        __builtin_unreachable();
    }

    void push(MarkItem item) {
        if (top == cap) {
            const uint64_t grown = cap == 0 ? 4096 : cap * 2;
            auto* next = static_cast<MarkItem*>(baf_sys_mmap(grown * sizeof(MarkItem)));
            for (uint64_t i = 0; i < top; ++i) {
                next[i] = stack[i];
            }
            baf_sys_munmap(stack, cap * sizeof(MarkItem));
            stack = next;
            cap = grown;
        }
        stack[top++] = item;
    }

    static void visit(void* ptr, void* raw) {
        auto* self = static_cast<Verifier*>(raw);
        const uintptr_t addr = reinterpret_cast<uintptr_t>(ptr);
        const uintptr_t entry = find_page(addr);
        if (entry == 0) {
            return;
        }
        if ((entry & kLargeEntryTag) != 0) {
            auto* obj = reinterpret_cast<LargeObj*>(entry & ~kLargeEntryTag);
            const uintptr_t start = reinterpret_cast<uintptr_t>(obj + 1);
            if (addr < start || addr - start >= (obj->payload_bytes > 0 ? obj->payload_bytes : 1) ||
                obj->reserved == g_alloc_epoch) {
                return;
            }
            obj->reserved = g_alloc_epoch;
            if (obj->birth_epoch != g_alloc_epoch && obj->marked == 0) {
                self->fail("large object", obj->type);
            }
            if (type_has_ptrs(obj->type)) {
                self->push(MarkItem{obj, 0, 1});
            }
            return;
        }
        auto* span = reinterpret_cast<GcSpan*>(entry);
        if (addr < span->data_base) {
            return;
        }
        const uint32_t slot = static_cast<uint32_t>((addr - span->data_base) >> span->slot_shift);
        const uint64_t bit = 1ULL << (slot & 63);
        const uint64_t offset = (addr - span->data_base) & ((1ULL << span->slot_shift) - 1);
        if (slot >= span->free_cursor || (span->alloc_bits[slot >> 6] & bit) == 0 ||
            (span->seen_bits[slot >> 6] & bit) != 0) {
            return;
        }
        if (!span->is_array_span) {
            if (offset >= (span->payload_bytes > 0 ? span->payload_bytes : 1)) {
                return;
            }
        } else {
            const auto* header = reinterpret_cast<const SmallArrHdr*>(addr - offset);
            const uint64_t payload = header->type != nullptr ? header->type->size * header->elem_count : 0;
            if (offset < sizeof(SmallArrHdr) || (span->has_ptrs && offset >= sizeof(SmallArrHdr) + (payload > 0 ? payload : 1))) {
                return;
            }
        }
        span->seen_bits[slot >> 6] |= bit;
        if (span->birth_epoch != g_alloc_epoch && (span->mark_bits[slot >> 6] & bit) == 0) {
            const auto* header = reinterpret_cast<const SmallArrHdr*>(addr - offset);
            self->fail(span->is_array_span ? "array" : "object", span->is_array_span ? header->type : span->type);
        }
        if (span->has_ptrs) {
            self->push(MarkItem{span, slot, 0});
        }
    }

    void trace(MarkItem item) {
        const BafTypeDesc* desc;
        uint8_t* payload;
        uint64_t count = 1;
        if (item.is_large != 0) {
            auto* obj = static_cast<LargeObj*>(item.owner);
            desc = obj->type;
            payload = reinterpret_cast<uint8_t*>(obj + 1);
            count = obj->elem_count;
            holder_is_new = obj->birth_epoch == g_alloc_epoch;
        } else {
            auto* span = static_cast<GcSpan*>(item.owner);
            holder_is_new = span->birth_epoch == g_alloc_epoch;
            desc = span->type;
            payload = reinterpret_cast<uint8_t*>(span->data_base + (static_cast<uintptr_t>(item.slot) << span->slot_shift));
            if (span->is_array_span) {
                const auto* header = reinterpret_cast<const SmallArrHdr*>(payload);
                desc = header->type;
                count = header->elem_count;
                payload += sizeof(SmallArrHdr);
            }
        }
        holder = desc;
        if (!type_has_ptrs(desc)) {
            return;
        }
        if (desc->trace_fn != nullptr) {
            desc->trace_fn(payload, visit, this);
            return;
        }
        for (uint64_t e = 0; e < count; ++e) {
            for (uint64_t i = 0; i < desc->ptr_count; ++i) {
                visit(load_slot(payload + e * desc->size + desc->ptr_offsets[i]), this);
            }
        }
    }
};

} // namespace

void verify_marks() {
    for (GcSpan* span = g_all_spans; span != nullptr; span = span->all_next) {
        for (uint64_t& word : span->seen_bits) {
            word = 0;
        }
    }
    Verifier verifier;
    for (BafGcFrame* frame = baf_gc_top; frame != nullptr; frame = frame->prev) {
        for (uint64_t i = 0; i < frame->root_count; ++i) {
            Verifier::visit(frame->roots[i], &verifier);
        }
    }
    mark_task_roots(Verifier::visit, &verifier);
    while (verifier.top > 0) {
        verifier.trace(verifier.stack[--verifier.top]);
    }
    baf_sys_munmap(verifier.stack, verifier.cap * sizeof(MarkItem));
}
#endif

void shutdown_marking() {
    __atomic_store_n(&markers_stopping, true, __ATOMIC_SEQ_CST);
    __atomic_add_fetch(&marker_signal, 1, __ATOMIC_SEQ_CST);
    baf_thread_detail::futex_wake(&marker_signal, INT32_MAX);
    for (uint32_t i = 0; i < marker_count; ++i) {
        for (int32_t tid = __atomic_load_n(&markers[i].tid, __ATOMIC_ACQUIRE); tid != 0;
             tid = __atomic_load_n(&markers[i].tid, __ATOMIC_ACQUIRE)) {
            baf_thread_detail::futex_wait(&markers[i].tid, tid, false);
        }
        baf_sys_munmap(markers[i].stack, kMarkerStackBytes + kMarkerGuardBytes);
    }
    marker_count = 0;
    __atomic_store_n(&markers_stopping, false, __ATOMIC_RELAXED);
    close_mark_phase();
    release_deferred_frees();
    queue_head = nullptr;
    queue_holders = 0;
    chunk_free = nullptr;
    while (chunk_slabs != nullptr) {
        MarkSlab* next = chunk_slabs->next;
        baf_sys_munmap(chunk_slabs, chunk_slabs->bytes);
        chunk_slabs = next;
    }
}

} // namespace baf_gc_detail

using namespace baf_gc_detail;

extern "C" {

// Shade every word about to be overwritten. Reading the destination object's
// words without their types only risks keeping an object for one extra cycle.
void baf_gc_write_barrier(void* dst, uint64_t bytes) {
    const uintptr_t entry = find_page(reinterpret_cast<uintptr_t>(dst));
    if (entry == 0) {
        return; // Stack or global storage, which the root snapshot covers.
    }
    if ((entry & kLargeEntryTag) != 0) {
        const auto* obj = reinterpret_cast<const LargeObj*>(entry & ~kLargeEntryTag);
        if (obj->birth_epoch == g_alloc_epoch || !type_has_ptrs(obj->type)) {
            return;
        }
    } else {
        const auto* span = reinterpret_cast<const GcSpan*>(entry);
        if (span->birth_epoch == g_alloc_epoch || !span->has_ptrs) {
            return;
        }
    }
    baf_gc_shade_words(dst, bytes);
}

void baf_gc_shade_words(const void* src, uint64_t bytes) {
    ShadeBuffer* buffer = current_shade_buffer();
    GcSpan* last_span = no_span();
    const auto* words = static_cast<const uint8_t*>(src);
    for (uint64_t off = 0; off + sizeof(void*) <= bytes; off += sizeof(void*)) {
        mark_pointer(load_slot(words + off), last_span, [buffer](MarkItem item) {
            if (buffer->count == kMarkChunkCap) {
                flush_shade_buffer(buffer);
            }
            buffer->items[buffer->count++] = item;
        });
    }
}

} // extern "C"
