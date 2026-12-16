#include "baf_runtime.h"

#include <cstdint>

namespace {
using u16_unaligned = uint16_t __attribute__((aligned(1), may_alias));
using u32_unaligned = uint32_t __attribute__((aligned(1), may_alias));
using u64_unaligned = uint64_t __attribute__((aligned(1), may_alias));
using v16u8 = uint8_t __attribute__((vector_size(16)));
struct __attribute__((packed, may_alias)) v16u8_unaligned {
    v16u8 v;
};

inline void store16(void* p, v16u8 val) {
    reinterpret_cast<v16u8_unaligned*>(p)->v = val;
}

inline v16u8 load16(const void* p) {
    return reinterpret_cast<const v16u8_unaligned*>(p)->v;
}
} // namespace

extern "C" {

void* baf_rt_memcpy(void* dst, const void* src, uint64_t n) {
    auto* d = static_cast<uint8_t*>(dst);
    const auto* s = static_cast<const uint8_t*>(src);
    if (n == 0) {
        return dst;
    }
    if (n == 1) {
        d[0] = s[0];
        return dst;
    }
    if (n <= 3) {
        *reinterpret_cast<u16_unaligned*>(d) = *reinterpret_cast<const u16_unaligned*>(s);
        d[n - 1] = s[n - 1];
        return dst;
    }
    if (n <= 7) {
        *reinterpret_cast<u32_unaligned*>(d) = *reinterpret_cast<const u32_unaligned*>(s);
        *reinterpret_cast<u32_unaligned*>(d + n - 4) = *reinterpret_cast<const u32_unaligned*>(s + n - 4);
        return dst;
    }
    if (n <= 15) {
        *reinterpret_cast<u64_unaligned*>(d) = *reinterpret_cast<const u64_unaligned*>(s);
        *reinterpret_cast<u64_unaligned*>(d + n - 8) = *reinterpret_cast<const u64_unaligned*>(s + n - 8);
        return dst;
    }
    if (n <= 32) {
        v16u8 lo = load16(s);
        v16u8 hi = load16(s + n - 16);
        store16(d, lo);
        store16(d + n - 16, hi);
        return dst;
    }
    uint64_t i = 0;
    while (i + 32 <= n) {
        store16(d + i, load16(s + i));
        store16(d + i + 16, load16(s + i + 16));
        i += 32;
    }
    v16u8 tail0 = load16(s + n - 32);
    v16u8 tail1 = load16(s + n - 16);
    store16(d + n - 32, tail0);
    store16(d + n - 16, tail1);
    return dst;
}

void* baf_rt_memmove(void* dst, const void* src, uint64_t n) {
    auto* d = static_cast<uint8_t*>(dst);
    const auto* s = static_cast<const uint8_t*>(src);
    if (d == s || n == 0) {
        return dst;
    }
    if (d < s || static_cast<uint64_t>(d - s) >= n) {
        return baf_rt_memcpy(dst, src, n);
    }
    const uint64_t diff = static_cast<uint64_t>(d - s);
    uint64_t i = n;
    if (diff >= 16) {
        while (i >= 16) {
            i -= 16;
            store16(d + i, load16(s + i));
        }
    } else if (diff >= 8) {
        while (i >= 8) {
            i -= 8;
            *reinterpret_cast<u64_unaligned*>(d + i) = *reinterpret_cast<const u64_unaligned*>(s + i);
        }
    }
    while (i > 0) {
        --i;
        d[i] = s[i];
    }
    return dst;
}

void* baf_rt_memset(void* dst, int32_t c, uint64_t n) {
    auto* d = static_cast<uint8_t*>(dst);
    const uint8_t v = static_cast<uint8_t>(c);
    if (n == 0) {
        return dst;
    }
    if (n == 1) {
        d[0] = v;
        return dst;
    }
    const uint64_t pat64 = static_cast<uint64_t>(v) * 0x0101010101010101ULL;
    if (n <= 3) {
        *reinterpret_cast<u16_unaligned*>(d) = static_cast<uint16_t>(pat64);
        d[n - 1] = v;
        return dst;
    }
    if (n <= 7) {
        *reinterpret_cast<u32_unaligned*>(d) = static_cast<uint32_t>(pat64);
        *reinterpret_cast<u32_unaligned*>(d + n - 4) = static_cast<uint32_t>(pat64);
        return dst;
    }
    if (n <= 15) {
        *reinterpret_cast<u64_unaligned*>(d) = pat64;
        *reinterpret_cast<u64_unaligned*>(d + n - 8) = pat64;
        return dst;
    }
    const v16u8 vec = {v, v, v, v, v, v, v, v, v, v, v, v, v, v, v, v};
    if (n <= 32) {
        store16(d, vec);
        store16(d + n - 16, vec);
        return dst;
    }
    uint64_t i = 0;
    while (i + 32 <= n) {
        store16(d + i, vec);
        store16(d + i + 16, vec);
        i += 32;
    }
    store16(d + n - 32, vec);
    store16(d + n - 16, vec);
    return dst;
}

int32_t baf_rt_memcmp(const void* a, const void* b, uint64_t n) {
    const auto* pa = static_cast<const uint8_t*>(a);
    const auto* pb = static_cast<const uint8_t*>(b);
    uint64_t i = 0;
    while (i + 8 <= n) {
        if (*reinterpret_cast<const u64_unaligned*>(pa + i) != *reinterpret_cast<const u64_unaligned*>(pb + i)) {
            break;
        }
        i += 8;
    }
    while (i < n) {
        if (pa[i] != pb[i]) {
            return (pa[i] < pb[i]) ? -1 : 1;
        }
        ++i;
    }
    return 0;
}

int64_t baf_rt_compare_strings(BafString a, BafString b) {
    const int64_t shared_len = a.len < b.len ? a.len : b.len;
    if (a.data != b.data) {
        const int32_t order = baf_rt_memcmp(a.data, b.data, shared_len);
        if (order != 0) {
            return order;
        }
    }
    return (a.len > b.len) - (a.len < b.len);
}

int64_t baf_rt_count_trailing_zeros(uint64_t bits) {
    return bits != 0 ? __builtin_ctzll(bits) : 64;
}

int64_t baf_rt_index_byte(uint64_t addr, int64_t len, uint8_t needle) {
    if (addr == 0 || len <= 0) {
        return -1;
    }
    const auto* data = reinterpret_cast<const uint8_t*>(addr);
    int64_t i = 0;
#if defined(__x86_64__)
    const v16u8 pat = {
        needle, needle, needle, needle, needle, needle, needle, needle,
        needle, needle, needle, needle, needle, needle, needle, needle,
    };
    using MaskVector = char __attribute__((vector_size(16)));
    while (len - i >= 16) {
        const v16u8 chunk = load16(data + i);
        const auto eq = (chunk == pat);
        const unsigned mask = static_cast<unsigned>(
            __builtin_ia32_pmovmskb128(reinterpret_cast<MaskVector>(eq)));
        if (mask != 0) {
            return i + __builtin_ctz(mask);
        }
        i += 16;
    }
#endif
    while (i < len) {
        if (data[i] == needle) {
            return i;
        }
        ++i;
    }
    return -1;
}

namespace {

inline bool bytes_equal(const uint8_t* a, const uint8_t* b, uint64_t n) {
    uint64_t i = 0;
    while (i + 8 <= n) {
        if (*reinterpret_cast<const u64_unaligned*>(a + i) !=
            *reinterpret_cast<const u64_unaligned*>(b + i)) {
            return false;
        }
        i += 8;
    }
    if (i + 4 <= n) {
        if (*reinterpret_cast<const u32_unaligned*>(a + i) !=
            *reinterpret_cast<const u32_unaligned*>(b + i)) {
            return false;
        }
        i += 4;
    }
    if (i + 2 <= n) {
        if (*reinterpret_cast<const u16_unaligned*>(a + i) !=
            *reinterpret_cast<const u16_unaligned*>(b + i)) {
            return false;
        }
        i += 2;
    }
    if (i < n && a[i] != b[i]) {
        return false;
    }
    return true;
}

} // namespace

int32_t baf_str_switch_short(const uint8_t* ptr, int64_t slen,
                             const BafStrSwitchShortEntry* table, uint64_t mask) {
    if (static_cast<uint64_t>(slen) > 8) {
        return -1;
    }
    const uint64_t len = static_cast<uint64_t>(slen);
    uint64_t key_bits = 0;
    if (len >= 4) {
        const uint32_t lo = *reinterpret_cast<const u32_unaligned*>(ptr);
        const uint32_t hi = *reinterpret_cast<const u32_unaligned*>(ptr + len - 4);
        key_bits = (static_cast<uint64_t>(hi) << 32) | static_cast<uint64_t>(lo);
    } else if (len >= 2) {
        const uint16_t lo = *reinterpret_cast<const u16_unaligned*>(ptr);
        const uint8_t hi = ptr[len - 1];
        key_bits = (static_cast<uint64_t>(hi) << 16) | static_cast<uint64_t>(lo);
    } else if (len == 1) {
        key_bits = ptr[0];
    }
    uint64_t h = (key_bits ^ (len * 0x9e3779b97f4a7c15ULL)) * 0xbf58476d1ce4e5b9ULL;
    uint64_t slot = (h ^ (h >> 32)) & mask;
    for (;;) {
        const BafStrSwitchShortEntry entry = table[slot];
        if (entry.case_id < 0) {
            return -1;
        }
        if (entry.key_bits == key_bits && entry.len == static_cast<uint32_t>(len)) {
            return entry.case_id;
        }
        slot = (slot + 1) & mask;
    }
}

int32_t baf_str_switch_long(const uint8_t* ptr, int64_t slen,
                            const BafStrSwitchLongEntry* table, uint64_t mask) {
    if (slen < 0) {
        return -1;
    }
    const uint64_t len = static_cast<uint64_t>(slen);
    uint64_t a = 0;
    uint64_t b = 0;
    if (len >= 8) {
        a = *reinterpret_cast<const u64_unaligned*>(ptr);
        b = *reinterpret_cast<const u64_unaligned*>(ptr + len - 8);
        if (len > 16) {
            b ^= *reinterpret_cast<const u64_unaligned*>(ptr + (len >> 1) - 4) * 0xbf58476d1ce4e5b9ULL;
        }
    } else if (len >= 4) {
        a = *reinterpret_cast<const u32_unaligned*>(ptr);
        b = *reinterpret_cast<const u32_unaligned*>(ptr + len - 4);
    } else if (len >= 2) {
        a = *reinterpret_cast<const u16_unaligned*>(ptr);
        b = ptr[len - 1];
    } else if (len == 1) {
        a = ptr[0];
    }
    uint64_t h = (a ^ (len * 0x9e3779b97f4a7c15ULL)) * 0xbf58476d1ce4e5b9ULL;
    h ^= b * 0x9e3779b97f4a7c15ULL;
    uint64_t slot = (h ^ (h >> 32)) & mask;
    for (;;) {
        const BafStrSwitchLongEntry entry = table[slot];
        if (entry.case_id < 0) {
            return -1;
        }
        if (entry.len == static_cast<uint32_t>(len) &&
            (len == 0 || bytes_equal(ptr, entry.ptr, len))) {
            return entry.case_id;
        }
        slot = (slot + 1) & mask;
    }
}

} // extern "C"
