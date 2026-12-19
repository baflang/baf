// Breaks the collector's committed memory into live payload, garbage, rounding,
// free space, caches, and metadata. With BAF_GC_FOOTPRINT=1 in the environment,
// the runtime takes a snapshot at the close of every cycle, keeps the largest,
// and prints it beside a snapshot taken at exit.

#include "gc_internal.hpp"
#include "sys_internal.hpp"

#include <fcntl.h>
#include <sys/syscall.h>

namespace baf_gc_detail {

namespace {

int g_report_state = -1; // -1 unknown, 0 off, 1 on
BafGcFootprint g_peak = {};
bool g_have_peak = false;

inline bool slot_bit(const uint64_t* bits, uint32_t slot) {
    return ((bits[slot >> 6] >> (slot & 63)) & 1ULL) != 0;
}

uint64_t committed_bytes(const BafGcFootprint& f) {
    return f.span_bytes + f.large_mapped_bytes + f.empty_span_cache_bytes + f.large_cache_bytes + f.retired_bytes +
           f.metadata_bytes;
}

void walk_spans(BafGcFootprint* out, bool at_close) {
    for (GcSpan* span = g_all_spans; span != nullptr; span = span->all_next) {
        ++out->span_count;
        out->span_bytes += kSpanSize;
        const uint64_t slot_size = span->slot_size;
        out->span_overhead_bytes += kSpanSize - static_cast<uint64_t>(span->capacity) * slot_size;
        const bool newborn = span->birth_epoch == g_alloc_epoch;
        for (uint32_t slot = 0; slot < span->capacity; ++slot) {
            if (slot >= span->free_cursor || !slot_bit(span->alloc_bits, slot)) {
                out->small_free_bytes += slot_size;
                continue;
            }
            if (at_close && !newborn && !slot_bit(span->mark_bits, slot)) {
                out->small_garbage_bytes += slot_size;
                continue;
            }
            uint64_t payload = span->payload_bytes;
            if (span->is_array_span) {
                const auto* hdr = reinterpret_cast<const SmallArrHdr*>(span->data_base +
                                                                       (static_cast<uintptr_t>(slot) << span->slot_shift));
                payload = hdr->type != nullptr ? hdr->elem_count * hdr->type->size : 0;
            }
            if (payload > slot_size) {
                payload = slot_size;
            }
            out->small_live_bytes += payload;
            out->small_rounding_bytes += slot_size - payload;
        }
    }
}

void walk_large(BafGcFootprint* out, bool at_close) {
    for (LargeObj* obj = g_large_objects; obj != nullptr; obj = obj->next) {
        ++out->large_count;
        out->large_mapped_bytes += obj->mmap_bytes;
        if (at_close && obj->marked == 0 && obj->birth_epoch != g_alloc_epoch) {
            out->large_garbage_bytes += obj->mmap_bytes;
            continue;
        }
        const uint64_t payload = obj->payload_bytes < obj->mmap_bytes ? obj->payload_bytes : obj->mmap_bytes;
        out->large_live_bytes += payload;
        out->large_rounding_bytes += obj->mmap_bytes - payload;
    }
}

// --- Output ---

struct Out {
    char buf[4096];
    int64_t len = 0;

    void str(const char* s) {
        while (*s != '\0' && len < static_cast<int64_t>(sizeof(buf))) {
            buf[len++] = *s++;
        }
    }
    void pad_to(int64_t col, int64_t line_start) {
        while (len - line_start < col && len < static_cast<int64_t>(sizeof(buf))) {
            buf[len++] = ' ';
        }
    }
    void u64(uint64_t v) {
        char tmp[24];
        int n = 0;
        do {
            tmp[n++] = static_cast<char>('0' + v % 10);
            v /= 10;
        } while (v > 0);
        while (n > 0 && len < static_cast<int64_t>(sizeof(buf))) {
            buf[len++] = tmp[--n];
        }
    }
    // Right-aligned in a field of width, with two decimals.
    void mib(uint64_t bytes, int64_t width) {
        const uint64_t hundredths = (bytes * 100 + (1ULL << 19)) >> 20;
        char tmp[32];
        int n = 0;
        tmp[n++] = static_cast<char>('0' + hundredths % 10);
        tmp[n++] = static_cast<char>('0' + (hundredths / 10) % 10);
        tmp[n++] = '.';
        uint64_t whole = hundredths / 100;
        do {
            tmp[n++] = static_cast<char>('0' + whole % 10);
            whole /= 10;
        } while (whole > 0);
        for (int64_t i = n; i < width; ++i) {
            str(" ");
        }
        while (n > 0 && len < static_cast<int64_t>(sizeof(buf))) {
            buf[len++] = tmp[--n];
        }
    }
    void flush() {
        (void)baf_sys_write(2, buf, len);
        len = 0;
    }
};

// Reads VmHWM and VmRSS from /proc/self/status, in bytes.
void read_rss(uint64_t* peak, uint64_t* now) {
    *peak = 0;
    *now = 0;
    const int64_t fd = baf_sys_detail::syscall(SYS_openat, static_cast<uint64_t>(AT_FDCWD),
                                               reinterpret_cast<uint64_t>("/proc/self/status"), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return;
    }
    char text[8192];
    int64_t len = 0;
    for (;;) {
        const int64_t n = baf_sys_detail::syscall(SYS_read, static_cast<uint64_t>(fd),
                                                  reinterpret_cast<uint64_t>(text + len), sizeof(text) - 1 - len);
        if (n <= 0) {
            break;
        }
        len += n;
    }
    (void)baf_sys_detail::syscall(SYS_close, static_cast<uint64_t>(fd));
    text[len] = '\0';
    const auto field = [&](const char* key) -> uint64_t {
        for (int64_t i = 0; i < len; ++i) {
            if (i != 0 && text[i - 1] != '\n') {
                continue;
            }
            int64_t k = 0;
            while (key[k] != '\0' && text[i + k] == key[k]) {
                ++k;
            }
            if (key[k] != '\0') {
                continue;
            }
            int64_t j = i + k;
            while (text[j] == ' ' || text[j] == '\t') {
                ++j;
            }
            uint64_t v = 0;
            while (text[j] >= '0' && text[j] <= '9') {
                v = v * 10 + static_cast<uint64_t>(text[j] - '0');
                ++j;
            }
            return v * 1024; // Reported in kB.
        }
        return 0;
    };
    *peak = field("VmHWM:");
    *now = field("VmRSS:");
}

} // namespace

bool footprint_report_enabled() {
    if (g_report_state >= 0) {
        return g_report_state == 1;
    }
    static constexpr char kKey[] = "BAF_GC_FOOTPRINT=";
    constexpr int64_t kKeyLen = sizeof(kKey) - 1;
    int state = 0;
    const int64_t envc = baf_os_envc();
    for (int64_t i = 0; i < envc; ++i) {
        uint8_t entry[kKeyLen + 2] = {};
        const int64_t n = baf_os_env_copy(i, entry, sizeof(entry));
        if (n <= kKeyLen) {
            continue;
        }
        bool match = true;
        for (int64_t k = 0; k < kKeyLen && match; ++k) {
            match = entry[k] == static_cast<uint8_t>(kKey[k]);
        }
        if (match) {
            state = (n == kKeyLen + 1 && entry[kKeyLen] == '0') ? 0 : 1;
        }
    }
    // The environment is read once the program has started. Before that, ask again later.
    if (envc > 0) {
        g_report_state = state;
    }
    return state == 1;
}

void collect_footprint(BafGcFootprint* out, bool at_close) {
    *out = {};
    out->classified = at_close ? 1 : 0;
    walk_spans(out, at_close);
    walk_large(out, at_close);
    out->empty_span_cache_bytes = empty_span_cache_bytes();
    out->large_cache_bytes = g_large_cache_bytes + g_thread_large_cache_bytes;
    out->retired_bytes = retired_mapping_bytes();
    // One directory word per 4 KiB heap page. Count the pages those words touch.
    const uint64_t heap_pages = (out->span_bytes + out->large_mapped_bytes + out->empty_span_cache_bytes +
                                 out->large_cache_bytes) >> kPageShift;
    out->metadata_bytes = span_table_bytes() + align_up_page(heap_pages * sizeof(uintptr_t));
}

void record_cycle_footprint(uint64_t collection, uint64_t goal) {
    if (!footprint_report_enabled()) {
        return;
    }
    BafGcFootprint f;
    collect_footprint(&f, true);
    f.collection = collection;
    f.heap_goal_bytes = goal;
    if (!g_have_peak || committed_bytes(f) > committed_bytes(g_peak)) {
        g_peak = f;
        g_have_peak = true;
    }
}

void report_footprint_at_exit(const BafGcFootprint& at_exit) {
    if (!footprint_report_enabled()) {
        return;
    }
    const BafGcFootprint none = {};
    const BafGcFootprint& peak = g_have_peak ? g_peak : none;
    Out o;
    constexpr int64_t kLabel = 34;
    constexpr int64_t kCol = 14;
    o.str("\nbaf gc footprint (MiB)");
    {
        const int64_t start = o.len - static_cast<int64_t>(sizeof("baf gc footprint (MiB)") - 1);
        o.pad_to(kLabel, start);
    }
    o.str("  peak cycle");
    if (g_have_peak) {
        o.str(" ");
        o.u64(peak.collection);
    } else {
        o.str(" -");
    }
    o.str("  exit, after GC\n");

    struct Row {
        const char* label;
        uint64_t peak;
        uint64_t exit;
    };
    const Row rows[] = {
        {"small live payload", peak.small_live_bytes, at_exit.small_live_bytes},
        {"small size-class rounding", peak.small_rounding_bytes, at_exit.small_rounding_bytes},
        {"small garbage (unmarked)", peak.small_garbage_bytes, at_exit.small_garbage_bytes},
        {"small free slots in spans", peak.small_free_bytes, at_exit.small_free_bytes},
        {"span headers and tails", peak.span_overhead_bytes, at_exit.span_overhead_bytes},
        {"large live payload", peak.large_live_bytes, at_exit.large_live_bytes},
        {"large header and page rounding", peak.large_rounding_bytes, at_exit.large_rounding_bytes},
        {"large garbage (unmarked)", peak.large_garbage_bytes, at_exit.large_garbage_bytes},
        {"empty span cache", peak.empty_span_cache_bytes, at_exit.empty_span_cache_bytes},
        {"large mapping cache", peak.large_cache_bytes, at_exit.large_cache_bytes},
        {"retired, not yet unmapped", peak.retired_bytes, at_exit.retired_bytes},
        {"metadata", peak.metadata_bytes, at_exit.metadata_bytes},
        {"= committed heap", committed_bytes(peak), committed_bytes(at_exit)},
        {"  live payload", peak.small_live_bytes + peak.large_live_bytes,
         at_exit.small_live_bytes + at_exit.large_live_bytes},
        {"  heap goal", peak.heap_goal_bytes, at_exit.heap_goal_bytes},
    };
    for (const Row& row : rows) {
        const int64_t start = o.len;
        o.str("  ");
        o.str(row.label);
        o.pad_to(kLabel, start);
        o.mib(row.peak, kCol);
        o.mib(row.exit, kCol);
        o.str("\n");
    }
    o.str("  spans / large objects");
    o.str("           ");
    o.u64(peak.span_count);
    o.str(" / ");
    o.u64(peak.large_count);
    o.str("   ");
    o.u64(at_exit.span_count);
    o.str(" / ");
    o.u64(at_exit.large_count);
    o.str("\n");
    uint64_t rss_peak = 0;
    uint64_t rss_now = 0;
    read_rss(&rss_peak, &rss_now);
    {
        const int64_t start = o.len;
        o.str("process rss (peak, now)");
        o.pad_to(kLabel, start);
        o.mib(rss_peak, kCol);
        o.mib(rss_now, kCol);
        o.str("\n");
    }
    o.flush();
}

} // namespace baf_gc_detail
