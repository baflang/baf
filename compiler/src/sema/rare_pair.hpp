#pragma once

#include <stdint.h>

#include "byte_rank.inc"

// Picks the two bytes of a needle to scan for: the rarest by byte_rank and
// the rarest at another offset, preferring a different value. Returns the
// first offset in the low 32 bits and the second in the high 32 bits.
// The compiler uses this too, for calls that it runs at compile time.
static inline int64_t pick_rare_pair(const uint8_t* needle, int64_t len) {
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
