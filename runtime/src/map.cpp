#include "gc_mark.hpp"
#include "sys_internal.hpp"
#include "thread_internal.hpp"

#include <cstdint>
#include <sys/syscall.h>
#include <time.h>

struct BafMap {
    const BafTypeDesc* key_desc;
    const BafTypeDesc* val_desc;
    bool key_is_string;
    bool using_inline_slots;
    uint32_t table_version; // Odd while rehash replaces the table.
    uint64_t cap;
    uint64_t len;
    uint64_t tombstones;
    uint64_t seed;
    uint8_t* states;
    uint8_t* keys;
    uint8_t* vals;
};

namespace {

using u64_unaligned = uint64_t __attribute__((aligned(1), may_alias));
using u32_unaligned = uint32_t __attribute__((aligned(1), may_alias));
using u16_unaligned = uint16_t __attribute__((aligned(1), may_alias));

alignas(64) uint64_t g_hash_secret[4] = {};
uint32_t g_hash_secret_state = 0; // 0 = uninitialized, 1 = initializing, 2 = ready
uint64_t g_map_seed_seq = 0;

constexpr uint8_t kSlotEmpty = 0;
// The high bit records occupancy. The low bits count live entries whose
// probes pass through the slot. A vacant slot with a count is a tombstone.
constexpr uint8_t kOccupiedBit = 0x80;
constexpr uint8_t kMaxCrossings = kOccupiedBit - 1;
constexpr uint64_t kInitialCapacity = 8;

inline bool is_occupied(uint8_t state) {
    return (state & kOccupiedBit) != 0;
}

inline void add_crossing(uint8_t& state) {
    state += (state & kMaxCrossings) != kMaxCrossings;
}

template <uint64_t Size>
struct InlineMap {
    BafMap map;
    alignas(8) uint8_t slots[Size - sizeof(BafMap)];
};

[[noreturn]] void panic_msg(const char* msg) {
    int64_t len = 0;
    while (msg[len] != '\0') {
        ++len;
    }
    if (len > 0) {
        (void)baf_sys_write(2, msg, len);
    }
    baf_sys_exit(1);
    __builtin_unreachable();
}

inline uint64_t splitmix64(uint64_t x) {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

inline void wymix(uint64_t& a, uint64_t& b) {
    const __uint128_t r = static_cast<__uint128_t>(a) * static_cast<__uint128_t>(b);
    a = static_cast<uint64_t>(r);
    b = static_cast<uint64_t>(r >> 64);
}

inline uint64_t wymum(uint64_t a, uint64_t b) {
    wymix(a, b);
    return a ^ b;
}

void ensure_hash_secret() {
    if (__atomic_load_n(&g_hash_secret_state, __ATOMIC_ACQUIRE) == 2) {
        return;
    }
    uint32_t expected = 0;
    if (__atomic_compare_exchange_n(&g_hash_secret_state, &expected, 1, false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        uint64_t raw[4] = {};
        const int64_t got = baf_os_getrandom(reinterpret_cast<uint8_t*>(raw),
                                             static_cast<int64_t>(sizeof(raw)));
        if (got != static_cast<int64_t>(sizeof(raw))) {
            struct timespec ts{};
            (void)baf_sys_detail::syscall(SYS_clock_gettime, CLOCK_MONOTONIC,
                                          reinterpret_cast<uint64_t>(&ts));
            const int64_t pid = baf_sys_detail::syscall(SYS_getpid, 0);
            uint64_t entropy = static_cast<uint64_t>(ts.tv_sec) * 0x9e3779b97f4a7c15ULL ^
                               static_cast<uint64_t>(ts.tv_nsec) ^
                               (static_cast<uint64_t>(pid) << 32) ^
                               reinterpret_cast<uintptr_t>(&raw) ^
                               reinterpret_cast<uintptr_t>(&ensure_hash_secret);
            for (int i = 0; i < 4; ++i) {
                entropy = splitmix64(entropy + static_cast<uint64_t>(i));
                raw[i] = entropy;
            }
        }
        // Keep every secret lane odd and non-zero for 128-bit multiplicative mixing.
        for (int i = 0; i < 4; ++i) {
            g_hash_secret[i] = raw[i] | 1ULL;
        }
        __atomic_store_n(&g_hash_secret_state, 2, __ATOMIC_RELEASE);
        return;
    }
    while (__atomic_load_n(&g_hash_secret_state, __ATOMIC_ACQUIRE) != 2) {
        baf_thread_detail::task_sleep_ns(1000);
    }
}

uint64_t next_map_seed(const BafMap* m) {
    const uint64_t seq = __atomic_fetch_add(&g_map_seed_seq, 1, __ATOMIC_RELAXED);
    return wymum(g_hash_secret[0] ^ reinterpret_cast<uintptr_t>(m),
                 (g_hash_secret[1] ^ splitmix64(seq)) | 1ULL);
}

inline uint64_t read_u64(const uint8_t* p) {
    return *reinterpret_cast<const u64_unaligned*>(p);
}

inline uint64_t read_u32(const uint8_t* p) {
    return static_cast<uint64_t>(*reinterpret_cast<const u32_unaligned*>(p));
}

inline uint64_t read_small(const uint8_t* p, uint64_t k) {
    return (static_cast<uint64_t>(p[0]) << 16) |
           (static_cast<uint64_t>(p[k >> 1]) << 8) |
           static_cast<uint64_t>(p[k - 1]);
}

inline uint64_t hash_u64(uint64_t x, uint64_t seed) {
    uint64_t a = x ^ g_hash_secret[1];
    uint64_t b = (seed ^ g_hash_secret[2]) | 1ULL;
    wymix(a, b);
    return wymum(a ^ g_hash_secret[0], b ^ g_hash_secret[3]);
}

uint64_t hash_bytes(const void* data, uint64_t len, uint64_t seed) {
    const auto* p = static_cast<const uint8_t*>(data);
    const uint64_t s0 = g_hash_secret[0];
    const uint64_t s1 = g_hash_secret[1];
    const uint64_t s2 = g_hash_secret[2];
    const uint64_t s3 = g_hash_secret[3];

    seed ^= wymum(seed ^ s0, s1);
    uint64_t a = 0;
    uint64_t b = 0;
    if (len <= 16) {
        if (len >= 4) {
            a = (read_u32(p) << 32) | read_u32(p + ((len >> 3) << 2));
            b = (read_u32(p + len - 4) << 32) | read_u32(p + len - 4 - ((len >> 3) << 2));
        } else if (len > 0) {
            a = read_small(p, len);
        }
    } else {
        uint64_t i = len;
        if (i > 48) {
            uint64_t see1 = seed;
            uint64_t see2 = seed;
            do {
                seed = wymum(read_u64(p) ^ s1, read_u64(p + 8) ^ seed);
                see1 = wymum(read_u64(p + 16) ^ s2, read_u64(p + 24) ^ see1);
                see2 = wymum(read_u64(p + 32) ^ s3, read_u64(p + 40) ^ see2);
                p += 48;
                i -= 48;
            } while (i > 48);
            seed ^= see1 ^ see2;
        }
        while (i > 16) {
            seed = wymum(read_u64(p) ^ s1, read_u64(p + 8) ^ seed);
            i -= 16;
            p += 16;
        }
        a = read_u64(p + i - 16);
        b = read_u64(p + i - 8);
    }
    a ^= s1;
    b ^= seed;
    wymix(a, b);
    return wymum(a ^ s0 ^ len, b ^ s1);
}

inline void copy_slot(void* dst, const void* src, uint64_t size) {
    if (size == 8) {
        *reinterpret_cast<u64_unaligned*>(dst) = *reinterpret_cast<const u64_unaligned*>(src);
    } else if (size == 4) {
        *reinterpret_cast<u32_unaligned*>(dst) = *reinterpret_cast<const u32_unaligned*>(src);
    } else if (size == 1) {
        *static_cast<uint8_t*>(dst) = *static_cast<const uint8_t*>(src);
    } else if (size == 16) {
        __builtin_memcpy(dst, src, 16);
    } else if (size > 0) {
        baf_rt_memcpy(dst, src, size);
    }
}

inline void zero_slot(void* dst, uint64_t size) {
    if (size == 8) {
        *reinterpret_cast<u64_unaligned*>(dst) = 0;
    } else if (size == 4) {
        *reinterpret_cast<u32_unaligned*>(dst) = 0;
    } else if (size == 1) {
        *static_cast<uint8_t*>(dst) = 0;
    } else if (size > 0) {
        baf_rt_memset(dst, 0, size);
    }
}

uint64_t hash_key(const BafMap* m, const void* key_ptr) {
    if (m->key_is_string) {
        const auto* s = static_cast<const BafString*>(key_ptr);
        if (s->data == nullptr || s->len <= 0) {
            return hash_bytes("", 0, m->seed);
        }
        return hash_bytes(s->data, static_cast<uint64_t>(s->len), m->seed);
    }
    const uint64_t ksize = m->key_desc->size;
    if (ksize == 8) {
        return hash_u64(*reinterpret_cast<const u64_unaligned*>(key_ptr), m->seed);
    }
    if (ksize == 4) {
        return hash_u64(static_cast<uint64_t>(*reinterpret_cast<const u32_unaligned*>(key_ptr)), m->seed);
    }
    if (ksize == 2) {
        return hash_u64(static_cast<uint64_t>(*reinterpret_cast<const u16_unaligned*>(key_ptr)), m->seed);
    }
    if (ksize == 1) {
        return hash_u64(static_cast<uint64_t>(*static_cast<const uint8_t*>(key_ptr)), m->seed);
    }
    return hash_bytes(key_ptr, ksize, m->seed);
}

bool keys_equal(const BafMap* m, const void* a, const void* b) {
    if (m->key_is_string) {
        const auto* sa = static_cast<const BafString*>(a);
        const auto* sb = static_cast<const BafString*>(b);
        if (sa->len != sb->len) {
            return false;
        }
        if (sa->len <= 0) {
            return true;
        }
        return baf_rt_memcmp(sa->data, sb->data, static_cast<uint64_t>(sa->len)) == 0;
    }
    const uint64_t ksize = m->key_desc->size;
    if (ksize == 8) {
        return *reinterpret_cast<const u64_unaligned*>(a) == *reinterpret_cast<const u64_unaligned*>(b);
    }
    if (ksize == 4) {
        return *reinterpret_cast<const u32_unaligned*>(a) == *reinterpret_cast<const u32_unaligned*>(b);
    }
    if (ksize == 1) {
        return *static_cast<const uint8_t*>(a) == *static_cast<const uint8_t*>(b);
    }
    return baf_rt_memcmp(a, b, ksize) == 0;
}

void trace_desc_fields(const uint8_t* base, const BafTypeDesc* desc, BafGcMarkCb mark_cb, void* ctx) {
    if (desc == nullptr || desc->ptr_count == 0 || desc->ptr_offsets == nullptr) {
        return;
    }
    for (uint64_t i = 0; i < desc->ptr_count; ++i) {
        void* child = __atomic_load_n(reinterpret_cast<void* const*>(base + desc->ptr_offsets[i]), __ATOMIC_RELAXED);
        mark_cb(child, ctx);
    }
}

// A slot's references disappear when its entry is deleted or overwritten.
inline void shade_slot(const uint8_t* slot, const BafTypeDesc* desc) {
    if (__builtin_expect(__atomic_load_n(&baf_gc_marking, __ATOMIC_RELAXED) != 0, 0) && desc->ptr_count != 0) {
        baf_gc_shade_words(slot, desc->size);
    }
}

} // namespace

extern "C" void baf_map_gc_trace(void* obj, BafGcMarkCb mark_cb, void* ctx) {
    BafMapTable table;
    baf_map_read_table(obj, &table);
    if (table.states != nullptr) {
        baf_map_trace_range(&table, 0, table.cap, mark_cb, ctx);
    }
}

namespace {

uint64_t slot_width(const BafTypeDesc* desc) {
    return desc->size > 0 ? desc->size : 1;
}

uint64_t table_bytes(const BafMap* m, uint64_t cap) {
    return cap * (1 + slot_width(m->key_desc) + slot_width(m->val_desc));
}

void baf_map_gc_finalize(void* obj) {
    auto* m = static_cast<BafMap*>(obj);
    if (m == nullptr || m->states == nullptr) {
        return;
    }
    if (!m->using_inline_slots) {
        baf_os_free(m->states);
        baf_gc_detail::resize_external_allocation(table_bytes(m, m->cap), 0);
    }
    m->states = nullptr;
    m->keys = nullptr;
    m->vals = nullptr;
}

const BafTypeDesc kMapTypeDesc = {
    "BafMap",
    sizeof(BafMap),
    0,
    nullptr,
    baf_map_gc_trace,
    baf_map_gc_finalize,
    nullptr,
};

template <uint64_t Size>
BafMap* make_inline_map(uint8_t*& slots) {
    static const BafTypeDesc desc = {
        "BafMap", sizeof(InlineMap<Size>), 0, nullptr, baf_map_gc_trace, baf_map_gc_finalize, nullptr,
    };
    auto* obj = static_cast<InlineMap<Size>*>(baf_gc_alloc(&desc));
    slots = obj->slots;
    return &obj->map;
}

void rehash(BafMap* m, uint64_t new_cap, uint8_t* inline_slots = nullptr) {
    uint8_t* old_states = m->states;
    uint8_t* old_keys = m->keys;
    uint8_t* old_vals = m->vals;
    uint64_t old_cap = m->cap;
    const bool old_inline = m->using_inline_slots;

    const uint64_t ksize = m->key_desc->size;
    const uint64_t vsize = m->val_desc->size;

    // Capacity is a multiple of eight, so each table starts aligned.
    const uint64_t keys_off = new_cap;
    const uint64_t vals_off = keys_off + new_cap * slot_width(m->key_desc);
    const uint64_t total_bytes = table_bytes(m, new_cap);

    auto* raw = inline_slots != nullptr ? inline_slots : static_cast<uint8_t*>(baf_os_alloc(total_bytes));
    if (!raw) {
        panic_msg("panic: out of memory allocating map\n");
    }

    uint8_t* states = raw;
    uint8_t* keys = raw + keys_off;
    uint8_t* vals = raw + vals_off;
    const uint64_t mask = new_cap - 1;
    for (uint64_t i = 0; i < old_cap; ++i) {
        if (is_occupied(old_states[i])) {
            const uint8_t* kptr = old_keys + i * ksize;
            const uint8_t* vptr = old_vals + i * vsize;
            uint64_t idx = hash_key(m, kptr) & mask;
            while (is_occupied(states[idx])) {
                add_crossing(states[idx]);
                idx = (idx + 1) & mask;
            }
            states[idx] = kOccupiedBit;
            copy_slot(keys + idx * ksize, kptr, ksize);
            copy_slot(vals + idx * vsize, vptr, vsize);
        }
    }

    // Swap in the filled table. A concurrent marker sees one table or the other.
    const uint32_t version = m->table_version;
    __atomic_store_n(&m->table_version, version + 1, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_store_n(&m->cap, new_cap, __ATOMIC_RELAXED);
    __atomic_store_n(&m->states, states, __ATOMIC_RELAXED);
    __atomic_store_n(&m->keys, keys, __ATOMIC_RELAXED);
    __atomic_store_n(&m->vals, vals, __ATOMIC_RELAXED);
    __atomic_store_n(&m->table_version, version + 2, __ATOMIC_RELEASE);
    m->using_inline_slots = inline_slots != nullptr;
    m->tombstones = 0;

    if (!old_inline && old_states != nullptr) {
        if (__atomic_load_n(&baf_gc_marking, __ATOMIC_RELAXED) != 0) {
            baf_gc_detail::defer_free_until_marked(old_states);
        } else {
            baf_os_free(old_states);
        }
    }
    const uint64_t old_bytes = old_inline ? 0 : table_bytes(m, old_cap);
    const uint64_t new_bytes = m->using_inline_slots ? 0 : total_bytes;
    baf_gc_detail::resize_external_allocation(old_bytes, new_bytes);
}

template <typename WriteValue>
uint8_t* map_write(BafMap* m, const void* key_ptr, WriteValue write_value) {
    if (m == nullptr) {
        panic_msg("panic: assignment to entry in nil map\n");
    }
    const uint64_t ksize = m->key_desc->size;
    const uint64_t vsize = m->val_desc->size;
    const uint64_t hash = hash_key(m, key_ptr);
    uint64_t mask = m->cap - 1;
    uint64_t home = hash & mask;
    uint64_t idx = home;
    uint64_t first_tombstone = UINT64_MAX;
    uint8_t* states = m->states;

    for (;;) {
        const uint8_t state = states[idx];
        if (state == kSlotEmpty) {
            uint64_t slot = idx;
            uint8_t new_state = kOccupiedBit;
            if (first_tombstone != UINT64_MAX) {
                slot = first_tombstone;
                new_state |= states[slot];
                --m->tombstones;
            } else if ((m->len + m->tombstones + 1) * 10 >= m->cap * 7) {
                // Only an insertion into an empty slot increases table usage.
                const uint64_t target_cap = (m->len * 2 >= m->cap) ? (m->cap * 2) : m->cap;
                rehash(m, target_cap);
                mask = m->cap - 1;
                states = m->states;
                home = hash & mask;
                idx = home;
                continue;
            }
            for (uint64_t crossed = home; crossed != slot; crossed = (crossed + 1) & mask) {
                add_crossing(states[crossed]);
            }
            copy_slot(m->keys + slot * ksize, key_ptr, ksize);
            uint8_t* value = m->vals + slot * vsize;
            write_value(value, vsize, true);
            states[slot] = new_state;
            ++m->len;
            return value;
        }
        if (!is_occupied(state)) {
            if (first_tombstone == UINT64_MAX) {
                first_tombstone = idx;
            }
        } else if (keys_equal(m, m->keys + idx * ksize, key_ptr)) {
            uint8_t* value = m->vals + idx * vsize;
            shade_slot(value, m->val_desc);
            write_value(value, vsize, false);
            return value;
        }
        idx = (idx + 1) & mask;
    }
}

uint64_t next_pow2(uint64_t v) {
    uint64_t p = kInitialCapacity;
    while (p < v) {
        p *= 2;
    }
    return p;
}

} // namespace

extern "C" {

void baf_map_read_table(const void* map, BafMapTable* out) {
    const auto* m = static_cast<const BafMap*>(map);
    for (;;) {
        const uint32_t version = __atomic_load_n(&m->table_version, __ATOMIC_ACQUIRE);
        if ((version & 1) == 0) {
            *out = BafMapTable{
                __atomic_load_n(&m->states, __ATOMIC_RELAXED),
                __atomic_load_n(&m->keys, __ATOMIC_RELAXED),
                __atomic_load_n(&m->vals, __ATOMIC_RELAXED),
                __atomic_load_n(&m->cap, __ATOMIC_RELAXED),
                m->key_desc,
                m->val_desc,
            };
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            if (__atomic_load_n(&m->table_version, __ATOMIC_RELAXED) == version) {
                return;
            }
        }
        baf_thread_detail::cpu_relax();
    }
}

void baf_map_trace_range(const BafMapTable* table, uint64_t begin, uint64_t end, BafGcMarkCb mark_cb, void* ctx) {
    const uint64_t ksize = table->key_desc->size;
    const uint64_t vsize = table->val_desc->size;
    for (uint64_t i = begin; i < end; ++i) {
        if (is_occupied(__atomic_load_n(&table->states[i], __ATOMIC_ACQUIRE))) {
            trace_desc_fields(table->keys + i * ksize, table->key_desc, mark_cb, ctx);
            trace_desc_fields(table->vals + i * vsize, table->val_desc, mark_cb, ctx);
        }
    }
}

BafMap* baf_map_make(const BafTypeDesc* key_desc, const BafTypeDesc* val_desc,
                   bool key_is_string, int64_t cap_hint) {
    ensure_hash_secret();
    // Map creation already permits GC. Rehash can also run inside writes, which must not collect.
    baf_gc_detail::poll_external_allocation_pressure();
    const uint64_t init_cap = cap_hint > static_cast<int64_t>(kInitialCapacity)
        ? next_pow2(static_cast<uint64_t>(cap_hint) * 2) : kInitialCapacity;
    uint8_t* slots = nullptr;
    BafMap* m = nullptr;
    if (init_cap == kInitialCapacity) {
        const uint64_t bytes = sizeof(BafMap) + init_cap * (1 + slot_width(key_desc) + slot_width(val_desc));
        if (bytes <= 128) {
            m = make_inline_map<128>(slots);
        } else if (bytes <= 256) {
            m = make_inline_map<256>(slots);
        } else if (bytes <= 512) {
            m = make_inline_map<512>(slots);
        }
    }
    if (m == nullptr) {
        m = static_cast<BafMap*>(baf_gc_alloc(&kMapTypeDesc));
    }
    m->key_desc = key_desc;
    m->val_desc = val_desc;
    m->key_is_string = key_is_string;
    m->seed = next_map_seed(m);
    rehash(m, init_cap, slots);
    return m;
}

int64_t baf_map_len(const BafMap* m) {
    return (m != nullptr) ? static_cast<int64_t>(m->len) : 0;
}

bool baf_map_get(const BafMap* m, const void* key_ptr, void* val_out, uint64_t nil_val_size) {
    if (m == nullptr || m->len == 0 || m->cap == 0) {
        if (val_out != nullptr) {
            zero_slot(val_out, m != nullptr ? m->val_desc->size : nil_val_size);
        }
        return false;
    }

    const uint64_t ksize = m->key_desc->size;
    const uint64_t vsize = m->val_desc->size;
    const uint64_t mask = m->cap - 1;
    uint64_t idx = hash_key(m, key_ptr) & mask;

    for (uint64_t probe = 0; probe < m->cap; ++probe) {
        uint8_t st = m->states[idx];
        if (st == kSlotEmpty) {
            break;
        }
        if (is_occupied(st) && keys_equal(m, m->keys + idx * ksize, key_ptr)) {
            if (val_out != nullptr) {
                copy_slot(val_out, m->vals + idx * vsize, vsize);
            }
            return true;
        }
        idx = (idx + 1) & mask;
    }

    if (val_out != nullptr) {
        zero_slot(val_out, vsize);
    }
    return false;
}

void baf_map_set(BafMap* m, const void* key_ptr, const void* val_ptr) {
    map_write(m, key_ptr, [&](uint8_t* value, uint64_t size, bool) {
        copy_slot(value, val_ptr, size);
    });
}

void* baf_map_find_or_insert(BafMap* m, const void* key_ptr) {
    return map_write(m, key_ptr, [](uint8_t* value, uint64_t size, bool inserted) {
        if (inserted) {
            zero_slot(value, size);
        }
    });
}

void baf_map_delete(BafMap* m, const void* key_ptr) {
    if (m == nullptr || m->len == 0 || m->cap == 0) {
        return;
    }
    const uint64_t ksize = m->key_desc->size;
    const uint64_t mask = m->cap - 1;
    const uint64_t home = hash_key(m, key_ptr) & mask;
    uint64_t idx = home;
    uint8_t* const states = m->states;

    for (uint64_t probe = 0; probe < m->cap; ++probe) {
        const uint8_t st = states[idx];
        if (st == kSlotEmpty) {
            return;
        }
        if (is_occupied(st) && keys_equal(m, m->keys + idx * ksize, key_ptr)) {
            shade_slot(m->keys + idx * ksize, m->key_desc);
            shade_slot(m->vals + idx * m->val_desc->size, m->val_desc);
            for (uint64_t crossed = home; crossed != idx; crossed = (crossed + 1) & mask) {
                auto& state = states[crossed];
                // A saturated count is sticky until rehash reconstructs it.
                if ((state & kMaxCrossings) != kMaxCrossings) {
                    if (--state == kSlotEmpty) {
                        --m->tombstones;
                    }
                }
            }
            const uint8_t remaining = st & kMaxCrossings;
            // Lookups, iteration and GC tracing skip vacant slots. Insertion
            // overwrites their payloads before marking them occupied again.
            states[idx] = remaining;
            m->tombstones += remaining != 0;
            --m->len;
            return;
        }
        idx = (idx + 1) & mask;
    }
}

BafMapIter baf_map_iter_init(BafMap* m) {
    return BafMapIter{m, 0};
}

void baf_map_iter_init_into(BafMap* m, BafMapIter* out) {
    if (out != nullptr) {
        out->map = m;
        out->index = 0;
    }
}

bool baf_map_iter_next(BafMapIter* it, void* key_out, void* val_out) {
    if (it == nullptr || it->map == nullptr) {
        return false;
    }
    BafMap* m = it->map;
    const uint64_t ksize = m->key_desc->size;
    const uint64_t vsize = m->val_desc->size;
    while (it->index < static_cast<int64_t>(m->cap)) {
        uint64_t idx = static_cast<uint64_t>(it->index++);
        if (is_occupied(m->states[idx])) {
            if (key_out != nullptr) {
                copy_slot(key_out, m->keys + idx * ksize, ksize);
            }
            if (val_out != nullptr) {
                copy_slot(val_out, m->vals + idx * vsize, vsize);
            }
            return true;
        }
    }
    return false;
}

} // extern "C"
