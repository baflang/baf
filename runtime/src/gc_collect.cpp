#include "gc_collect_internal.hpp"
#include "thread_internal.hpp"

namespace baf_gc_detail {

uint64_t g_sweep_epoch = 0;

namespace {

constexpr uint64_t kMarkStackInitCap = 4096;

MarkItem* g_mark_stack = nullptr;
uint64_t g_mark_cap = 0;
uint64_t g_mark_top = 0;

GcSpan* sweep_cursor = nullptr;
LargeObj* large_sweep_cursor = nullptr;
bool sweep_pending = false;

constexpr uint64_t kPersistentIndexMinExtents = 4096;

struct LargeRange {
    uintptr_t start;
    uintptr_t end;
    LargeObj* obj;
};

LargeRange* transient_index = nullptr;
uint64_t transient_capacity = 0;
bool persistent_index = false;
LargeObj* large_address_root = nullptr;
uint64_t large_address_count = 0;
uintptr_t large_address_min = UINTPTR_MAX;
uintptr_t large_address_max = 0;

uintptr_t large_start(const LargeObj* obj) {
    return reinterpret_cast<uintptr_t>(obj + 1);
}

uint64_t large_priority(const LargeObj* obj) {
    // Mix mapping addresses to keep neighboring extents from forming a long branch.
    uint64_t value = reinterpret_cast<uintptr_t>(obj) >> 12;
    value = (value ^ (value >> 30)) * 0xbf58476d1ce4e5b9ULL;
    value = (value ^ (value >> 27)) * 0x94d049bb133111ebULL;
    return value ^ (value >> 31);
}

LargeObj* insert_extent(LargeObj* root, LargeObj* obj, uint64_t priority) {
    if (root == nullptr) {
        return obj;
    }
    if (reinterpret_cast<uintptr_t>(obj) < reinterpret_cast<uintptr_t>(root)) {
        root->address_left = insert_extent(root->address_left, obj, priority);
        if (root->address_left == obj && priority > large_priority(root)) {
            root->address_left = obj->address_right;
            obj->address_right = root;
            return obj;
        }
    } else {
        root->address_right = insert_extent(root->address_right, obj, priority);
        if (root->address_right == obj && priority > large_priority(root)) {
            root->address_right = obj->address_left;
            obj->address_left = root;
            return obj;
        }
    }
    return root;
}

LargeObj* join_extents(LargeObj* left, LargeObj* right) {
    if (left == nullptr) {
        return right;
    }
    if (right == nullptr) {
        return left;
    }
    if (large_priority(left) > large_priority(right)) {
        left->address_right = join_extents(left->address_right, right);
        return left;
    }
    right->address_left = join_extents(left, right->address_left);
    return right;
}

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
    prepare_large_index_for_mark();
    const int64_t roots_started = baf_time_monotonic_ns();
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

    const int64_t mark_started = baf_time_monotonic_ns();
    g_last_cycle.roots_ns = mark_started - roots_started;
    g_last_cycle.mark_workers = g_mark_top != 0 ? 1 : 0;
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
    g_last_cycle.mark_ns = baf_time_monotonic_ns() - mark_started;
}

bool sweep_one_span(GcSpan* span) {
    if (span->has_finalizer) {
        return sweep_span_with_finalizer(span);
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
            return false;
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
        return false;
    }
    if (freed > 0 && !span->in_partial) {
        link_partial_span(span);
    }

    return true;
}

bool sweep_for_epoch(GcSpan* span) {
    if (span == sweep_cursor) {
        sweep_cursor = span->all_next;
    }
    if (span->sweep_epoch == g_sweep_epoch) {
        return true;
    }
    span->sweep_epoch = g_sweep_epoch;
    return sweep_one_span(span);
}

void finish_sweep_if_complete() {
    if (sweep_cursor == nullptr && large_sweep_cursor == nullptr) {
        shrink_span_table();
        __atomic_store_n(&sweep_pending, false, __ATOMIC_RELAXED);
    }
}

} // namespace

namespace {

void add_to_persistent_index(LargeObj* obj) {
    obj->address_left = nullptr;
    obj->address_right = nullptr;
    large_address_root = insert_extent(large_address_root, obj, large_priority(obj));
    const uintptr_t start = large_start(obj);
    const uintptr_t end = start + (obj->payload_bytes > 0 ? obj->payload_bytes : 1);
    if (start < large_address_min) {
        large_address_min = start;
    }
    if (end > large_address_max) {
        large_address_max = end;
    }
}

} // namespace

void index_large_object(LargeObj* obj) {
    ++large_address_count;
    if (persistent_index) {
        add_to_persistent_index(obj);
    }
}

void maybe_activate_persistent_index() {
    if (persistent_index || large_address_count < kPersistentIndexMinExtents) {
        return;
    }
    large_address_min = UINTPTR_MAX;
    large_address_max = 0;
    for (LargeObj* obj = g_large_objects; obj != nullptr; obj = obj->next) {
        add_to_persistent_index(obj);
    }
    for (LargeObj* obj = large_sweep_cursor; obj != nullptr; obj = obj->next) {
        add_to_persistent_index(obj);
    }
    persistent_index = true;
}

void prepare_large_index_for_mark() {
    if (persistent_index) {
        return;
    }
    const uint64_t count = large_address_count;
    large_address_min = UINTPTR_MAX;
    large_address_max = 0;
    if (count == 0) {
        return;
    }
    const int64_t started = baf_time_monotonic_ns();
    if (count > transient_capacity) {
        uint64_t capacity = transient_capacity == 0 ? 256 : transient_capacity;
        while (capacity < count) {
            capacity *= 2;
        }
        auto* index = static_cast<LargeRange*>(baf_sys_mmap(align_up_page(capacity * sizeof(LargeRange))));
        if (index == nullptr) {
            panic_gc("panic: out of memory building GC large-object index", 0, false);
        }
        if (transient_index != nullptr) {
            baf_sys_munmap(transient_index, align_up_page(transient_capacity * sizeof(LargeRange)));
        }
        transient_index = index;
        transient_capacity = capacity;
    }

    uint64_t i = 0;
    for (LargeObj* obj = g_large_objects; obj != nullptr; obj = obj->next) {
        const uintptr_t start = large_start(obj);
        const uintptr_t end = start + (obj->payload_bytes > 0 ? obj->payload_bytes : 1);
        transient_index[i++] = LargeRange{start, end, obj};
        if (end > large_address_max) {
            large_address_max = end;
        }
    }
    for (uint64_t k = count / 2; k > 0; --k) {
        large_sift_down(transient_index, count, k - 1);
    }
    for (uint64_t n = count; n > 1; --n) {
        const LargeRange tmp = transient_index[0];
        transient_index[0] = transient_index[n - 1];
        transient_index[n - 1] = tmp;
        large_sift_down(transient_index, n - 1, 0);
    }
    large_address_min = transient_index[0].start;
    g_last_cycle.prepare_ns += baf_time_monotonic_ns() - started;
}

void unindex_large_object(LargeObj* obj) {
    --large_address_count;
    if (!persistent_index) {
        return;
    }
    LargeObj** link = &large_address_root;
    const uintptr_t address = reinterpret_cast<uintptr_t>(obj);
    while (*link != obj) {
        link = address < reinterpret_cast<uintptr_t>(*link) ? &(*link)->address_left : &(*link)->address_right;
    }
    *link = join_extents(obj->address_left, obj->address_right);
    if (large_address_root == nullptr) {
        large_address_min = UINTPTR_MAX;
        large_address_max = 0;
    }
}

LargeObj* find_large_object(uintptr_t addr) {
    if (addr < large_address_min || addr >= large_address_max) {
        return nullptr;
    }
    if (!persistent_index) {
        uint64_t lo = 0;
        uint64_t hi = large_address_count;
        while (lo < hi) {
            const uint64_t mid = lo + (hi - lo) / 2;
            if (transient_index[mid].start <= addr) {
                lo = mid + 1;
            } else {
                hi = mid;
            }
        }
        if (lo != 0 && addr < transient_index[lo - 1].end) {
            return transient_index[lo - 1].obj;
        }
        return nullptr;
    }
    LargeObj* cur = large_address_root;
    while (cur != nullptr) {
        const uintptr_t start = large_start(cur);
        if (addr < start) {
            cur = cur->address_left;
        } else {
            const uint64_t bytes = cur->payload_bytes > 0 ? cur->payload_bytes : 1;
            if (addr - start < bytes) {
                return cur;
            }
            cur = cur->address_right;
        }
    }
    return nullptr;
}

uint64_t active_large_count() {
    return large_address_count;
}

void clear_large_object_index() {
    if (transient_index != nullptr) {
        baf_sys_munmap(transient_index, align_up_page(transient_capacity * sizeof(LargeRange)));
        transient_index = nullptr;
        transient_capacity = 0;
    }
    persistent_index = false;
    large_address_root = nullptr;
    large_address_count = 0;
    large_address_min = UINTPTR_MAX;
    large_address_max = 0;
}

bool sweep_span_with_finalizer(GcSpan* span) {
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
        return false;
    }
    if (freed > 0 && !span->in_partial) {
        link_partial_span(span);
    }
    return true;
}

namespace {

bool sweep_large_object(LargeObj* obj) {
    if (obj->marked != 0) {
        obj->marked = 0;
        return true;
    }

    unindex_large_object(obj);
    if (obj->type != nullptr && obj->type->finalize_fn != nullptr) {
        obj->type->finalize_fn(obj + 1);
    }
    const uint64_t bytes = obj->payload_bytes;
    g_bytes_allocated = g_bytes_allocated >= bytes ? g_bytes_allocated - bytes : 0;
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
        retire_mapping(obj, obj->mmap_bytes);
    }
    return false;
}

} // namespace

void sweep_large_objects() {
    const int64_t started = baf_time_monotonic_ns();
    LargeObj** link = &g_large_objects;
    while (*link != nullptr) {
        LargeObj* obj = *link;
        LargeObj* next = obj->next;
        if (sweep_large_object(obj)) {
            link = &obj->next;
        } else {
            *link = next;
        }
    }
    g_last_cycle.large_sweep_ns = baf_time_monotonic_ns() - started;
}

void start_lazy_sweep() {
    ++g_sweep_epoch;
    sweep_cursor = g_all_spans;
    large_sweep_cursor = g_large_objects;
    g_large_objects = nullptr;
    g_last_cycle.lazy_sweep_spans = active_span_count();
    g_last_cycle.lazy_sweep_large_objects = active_large_count();
    __atomic_store_n(&sweep_pending, sweep_cursor != nullptr || large_sweep_cursor != nullptr, __ATOMIC_RELAXED);
}

bool has_pending_sweep() {
    return __atomic_load_n(&sweep_pending, __ATOMIC_RELAXED);
}

void sweep_pending_objects(uint64_t limit) {
    while (large_sweep_cursor != nullptr && limit > 0) {
        LargeObj* obj = large_sweep_cursor;
        large_sweep_cursor = obj->next;
        if (sweep_large_object(obj)) {
            obj->next = g_large_objects;
            g_large_objects = obj;
        }
        --limit;
    }
    while (sweep_cursor != nullptr && limit > 0) {
        sweep_for_epoch(sweep_cursor);
        --limit;
    }
    finish_sweep_if_complete();
}

GcSpan* sweep_partial_span(SpanBucket* bucket, uint64_t limit) {
    if (!has_pending_sweep()) {
        return bucket->partial_head;
    }
    for (uint64_t i = 0; i < limit; ++i) {
        GcSpan* span = bucket->partial_head;
        if (span == nullptr) {
            break;
        }
        if (sweep_for_epoch(span)) {
            return span;
        }
    }
    return nullptr;
}

void collect_heap(bool lazy_sweep) {
    if (baf_thread_detail::gc_worker_count() > 1 &&
        baf_thread_detail::hooks.collect_heap_parallel != nullptr) {
        baf_thread_detail::hooks.collect_heap_parallel(lazy_sweep);
        return;
    }
    mark_from_roots_serial();
    const int64_t sweep_started = baf_time_monotonic_ns();
    if (lazy_sweep) {
        start_lazy_sweep();
    } else {
        for (GcSpan* span = g_all_spans; span != nullptr;) {
            GcSpan* next = span->all_next;
            sweep_one_span(span);
            span = next;
        }
        shrink_span_table();
        sweep_large_objects();
    }
    g_last_cycle.sweep_ns = baf_time_monotonic_ns() - sweep_started;
}

void shutdown_mark_stack() {
    if (g_mark_stack != nullptr) {
        baf_sys_munmap(g_mark_stack, align_up_page(g_mark_cap * sizeof(MarkItem)));
        g_mark_stack = nullptr;
    }
    g_mark_cap = 0;
    g_mark_top = 0;
    sweep_cursor = nullptr;
    large_sweep_cursor = nullptr;
    g_sweep_epoch = 0;
    __atomic_store_n(&sweep_pending, false, __ATOMIC_RELAXED);
}

} // namespace baf_gc_detail
