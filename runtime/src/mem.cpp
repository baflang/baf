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

inline v16u8 splat(uint8_t byte) {
    return v16u8{} + byte;
}

#if defined(__x86_64__)
// One bit per lane, set where chunk equals pattern.
inline unsigned byte_mask(v16u8 chunk, v16u8 pattern) {
    using MaskVector = char __attribute__((vector_size(16)));
    return static_cast<unsigned>(
        __builtin_ia32_pmovmskb128(reinterpret_cast<MaskVector>(chunk == pattern)));
}
#endif

inline bool bytes_equal(const uint8_t* a, const uint8_t* b, int64_t n) {
    int64_t i = 0;
    for (; i + 8 <= n; i += 8) {
        if (*reinterpret_cast<const u64_unaligned*>(a + i) != *reinterpret_cast<const u64_unaligned*>(b + i)) {
            return false;
        }
    }
    for (; i < n; ++i) {
        if (a[i] != b[i]) {
            return false;
        }
    }
    return true;
}

#include "byte_rank.inc"
} // namespace

extern "C" {

// memmove also uses this for overlapping moves to a lower address, so every size
// class reads the end of the source before writing over it.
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
        const uint32_t lo = *reinterpret_cast<const u32_unaligned*>(s);
        const uint32_t hi = *reinterpret_cast<const u32_unaligned*>(s + n - 4);
        *reinterpret_cast<u32_unaligned*>(d) = lo;
        *reinterpret_cast<u32_unaligned*>(d + n - 4) = hi;
        return dst;
    }
    if (n <= 15) {
        const uint64_t lo = *reinterpret_cast<const u64_unaligned*>(s);
        const uint64_t hi = *reinterpret_cast<const u64_unaligned*>(s + n - 8);
        *reinterpret_cast<u64_unaligned*>(d) = lo;
        *reinterpret_cast<u64_unaligned*>(d + n - 8) = hi;
        return dst;
    }
    if (n <= 32) {
        v16u8 lo = load16(s);
        v16u8 hi = load16(s + n - 16);
        store16(d, lo);
        store16(d + n - 16, hi);
        return dst;
    }
    // The loop can overwrite the end of an overlapping source.
    const v16u8 tail0 = load16(s + n - 32);
    const v16u8 tail1 = load16(s + n - 16);
    uint64_t i = 0;
    while (i + 32 <= n) {
        store16(d + i, load16(s + i));
        store16(d + i + 16, load16(s + i + 16));
        i += 32;
    }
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

int64_t baf_rt_last_index_byte(uint64_t addr, int64_t len, uint8_t needle) {
    if (addr == 0 || len <= 0) {
        return -1;
    }
    const auto* data = reinterpret_cast<const uint8_t*>(addr);
    int64_t i = len;
#if defined(__x86_64__)
    while (i >= 16) {
        const unsigned mask = byte_mask(load16(data + i - 16), splat(needle));
        if (mask != 0) {
            return i - 16 + (31 - __builtin_clz(mask));
        }
        i -= 16;
    }
#endif
    while (i > 0) {
        --i;
        if (data[i] == needle) {
            return i;
        }
    }
    return -1;
}

// Counts with 16 byte lanes at a time on every target: each lane counts its
// own matches, and the lanes are summed before any of them can overflow.
int64_t baf_rt_count_byte(uint64_t addr, int64_t len, uint8_t needle) {
    if (addr == 0 || len <= 0) {
        return 0;
    }
    const auto* data = reinterpret_cast<const uint8_t*>(addr);
    const v16u8 pat = splat(needle);
    int64_t count = 0;
    int64_t i = 0;
    while (len - i >= 16) {
        int64_t blocks = (len - i) / 16;
        if (blocks > 255) {
            blocks = 255;
        }
        v16u8 lanes = {};
        for (int64_t b = 0; b < blocks; ++b) {
            // A matching lane compares as all ones, that is minus one.
            lanes -= reinterpret_cast<v16u8>(load16(data + i) == pat);
            i += 16;
        }
        for (int lane = 0; lane < 16; ++lane) {
            count += lanes[lane];
        }
    }
    for (; i < len; ++i) {
        count += data[i] == needle;
    }
    return count;
}

// Picks the two bytes of a needle to scan for: the rarest by byte_rank and
// the rarest at another offset, preferring a different value. Returns the
// first offset in the low 32 bits and the second in the high 32 bits.
int64_t baf_rt_rare_pair(uint64_t addr, int64_t len) {
    const auto* needle = reinterpret_cast<const uint8_t*>(addr);
    if (len < 2) {
        return 0;
    }
    int64_t first = 0;
    for (int64_t i = 1; i < len; ++i) {
        if (byte_rank[needle[i]] < byte_rank[needle[first]]) {
            first = i;
        }
    }
    int64_t second = first == 0 ? 1 : 0;
    for (int64_t i = 0; i < len; ++i) {
        if (i == first) {
            continue;
        }
        const bool distinct = needle[i] != needle[first];
        const bool second_distinct = needle[second] != needle[first];
        if ((distinct && !second_distinct) ||
            (distinct == second_distinct && byte_rank[needle[i]] < byte_rank[needle[second]])) {
            second = i;
        }
    }
    return first | (second << 32);
}

// Returns the first offset of needle in haystack, or -1. Candidates are the
// offsets where both bytes of pair (from baf_rt_rare_pair) are in place,
// tested 16 offsets at a time.
int64_t baf_rt_index_pair(uint64_t haystack_addr, int64_t haystack_len, uint64_t needle_addr,
                          int64_t needle_len, int64_t pair) {
    if (needle_len == 0) {
        return 0;
    }
    if (needle_len > haystack_len || haystack_addr == 0) {
        return -1;
    }
    const auto* haystack = reinterpret_cast<const uint8_t*>(haystack_addr);
    const auto* needle = reinterpret_cast<const uint8_t*>(needle_addr);
    const int64_t first = pair & 0xffffffff;
    const int64_t second = pair >> 32;
    const int64_t last = haystack_len - needle_len;
    int64_t i = 0;
#if defined(__x86_64__)
    if (last >= 15) {
        const v16u8 first_pat = splat(needle[first]);
        const v16u8 second_pat = splat(needle[second]);
        for (;;) {
            if (i > last - 15) {
                if (i > last) {
                    return -1;
                }
                // The final block overlaps offsets that were already tried.
                const int64_t start = last - 15;
                unsigned mask = byte_mask(load16(haystack + start + first), first_pat) &
                                byte_mask(load16(haystack + start + second), second_pat);
                mask &= ~0u << (i - start);
                while (mask != 0) {
                    const int64_t at = start + __builtin_ctz(mask);
                    if (bytes_equal(haystack + at, needle, needle_len)) {
                        return at;
                    }
                    mask &= mask - 1;
                }
                return -1;
            }
            unsigned mask = byte_mask(load16(haystack + i + first), first_pat) &
                            byte_mask(load16(haystack + i + second), second_pat);
            while (mask != 0) {
                const int64_t at = i + __builtin_ctz(mask);
                if (bytes_equal(haystack + at, needle, needle_len)) {
                    return at;
                }
                mask &= mask - 1;
            }
            i += 16;
        }
    }
#endif
    const uint8_t first_byte = needle[first];
    const uint8_t second_byte = needle[second];
    while (i <= last) {
        const int64_t skip = baf_rt_index_byte(haystack_addr + i + first, last - i + 1, first_byte);
        if (skip < 0) {
            return -1;
        }
        i += skip;
        if (haystack[i + second] == second_byte && bytes_equal(haystack + i, needle, needle_len)) {
            return i;
        }
        ++i;
    }
    return -1;
}

} // extern "C"
