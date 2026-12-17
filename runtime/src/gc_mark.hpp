#pragma once

#include "gc_internal.hpp"

// Snapshot-at-the-beginning marking.
//
// A cycle opens with a short pause that records every root. From then until the
// closing pause, a write barrier shades the references that tasks overwrite, so
// everything reachable at the opening pause gets marked no matter how the graph
// changes. Storage allocated meanwhile is live by birth epoch. Roots are never
// scanned again.

namespace baf_gc_detail __attribute__((visibility("hidden"))) {

enum class MarkMode {
    Paused,     // The caller has stopped the world.
    Task,       // A task helping out. Returns when a pause is requested.
    Background, // A collector thread.
};

// Both run inside the opening pause.
void open_mark_phase();
void scan_roots();

// Trace until `deadline_ns`, `max_units` of work, or the queue runs dry.
// Returns the work done. Units approximate one traced object each.
uint64_t drain_mark_queue(MarkMode mode, int64_t deadline_ns, uint64_t max_units);

// No queued or in-flight work. Shade buffers may still hold some.
bool mark_queue_idle();
uint64_t mark_units_done();
uint32_t mark_participants();

void flush_shade_buffer(ShadeBuffer* buffer);
void close_mark_phase();
#ifdef BAF_GC_VERIFY
// Trace the heap from scratch and panic if anything reachable was not marked.
void verify_marks();
#endif
void release_deferred_frees();

// The calling worker's buffer, or the only one when no task runtime is present.
ShadeBuffer* current_shade_buffer();

void wake_background_markers();
void shutdown_marking();

} // namespace baf_gc_detail

// A map's table can be replaced while it is being traced. The collector reads
// one consistent view and scans it in ranges.
struct BafMapTable {
    const uint8_t* states;
    const uint8_t* keys;
    const uint8_t* vals;
    uint64_t cap;
    const BafTypeDesc* key_desc;
    const BafTypeDesc* val_desc;
};

extern "C" {
void baf_map_gc_trace(void* obj, BafGcMarkCb mark_cb, void* ctx);
void baf_map_read_table(const void* map, BafMapTable* out);
void baf_map_trace_range(const BafMapTable* table, uint64_t begin, uint64_t end, BafGcMarkCb mark_cb, void* ctx);
}
