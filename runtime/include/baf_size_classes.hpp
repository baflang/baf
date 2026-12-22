// Size classes of the collector's small-object slots. The runtime allocates
// from them, and the compiler inlines the single-threaded allocation fast path,
// which advances by the slot size of an object's class, so both read this table.
#pragma once

#include <cstdint>

namespace baf_size_classes {

// 16 bytes apart up to 128, then about a quarter apart. Past 1024, each class
// is the largest multiple of 16 that fits a whole number of slots in a 16 KiB
// span. Every class is a multiple of 8, which is the strictest alignment of
// any Baf type.
inline constexpr uint32_t kSizes[] = {
    8,    16,   24,   32,   48,   64,   80,   96,   112,  128,
    160,  192,  224,  256,  320,  384,  448,  512,  640,  768,
    896,  1024, 1312, 1568, 1968, 2240, 2624, 3152, 3936, 4096,
};
inline constexpr uint64_t kCount = sizeof(kSizes) / sizeof(kSizes[0]);
inline constexpr uint64_t kMaxSmallBytes = 4096;
static_assert(kSizes[kCount - 1] == kMaxSmallBytes);

namespace detail {

struct Index {
    // Class of each size rounded up to a multiple of 8.
    uint8_t by_8[kMaxSmallBytes / 8 + 1];
};

constexpr Index make_index() {
    Index index{};
    uint8_t cls = 0;
    for (uint64_t i = 0; i <= kMaxSmallBytes / 8; ++i) {
        while (kSizes[cls] < i * 8) {
            ++cls;
        }
        index.by_8[i] = cls;
    }
    return index;
}

inline constexpr Index kIndex = make_index();

} // namespace detail

// The class of a slot that holds size bytes, for 1 <= size <= kMaxSmallBytes.
constexpr uint8_t class_of(uint64_t size) {
    return detail::kIndex.by_8[(size + 7) >> 3];
}

// The slot size for an object of size bytes; zero-size objects take a slot of 8.
constexpr uint32_t slot_size_for(uint64_t size) {
    return kSizes[class_of(size > 0 ? size : 1)];
}

// ceil(2^32 / size). For any offset below 2^20, (offset * reciprocal) >> 32
// equals offset / size: the error, offset * (reciprocal * size - 2^32) / 2^32,
// stays under 1 / size because both factors are below 2^20 and 2^12.
constexpr uint32_t reciprocal(uint32_t size) {
    return static_cast<uint32_t>(((uint64_t{1} << 32) + size - 1) / size);
}

static_assert(class_of(1) == 0 && class_of(8) == 0 && class_of(9) == 1 && class_of(129) == 10);
static_assert(class_of(1025) == 22 && class_of(4096) == kCount - 1);

} // namespace baf_size_classes
