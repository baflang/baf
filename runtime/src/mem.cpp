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

} // extern "C"
