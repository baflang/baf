#include "baf_runtime.h"

#include <cstdint>

#if defined(__x86_64__)
namespace {
using ByteVector = uint8_t __attribute__((vector_size(16)));
using MaskVector = char __attribute__((vector_size(16)));

struct __attribute__((packed, may_alias)) UnalignedBytes {
    ByteVector value;
};
} // namespace
#endif

extern "C" int64_t baf_json_scan_string(uint64_t addr, int64_t len) {
    const auto* data = reinterpret_cast<const uint8_t*>(addr);
    int64_t i = 0;
#if defined(__x86_64__)
    // A quoted string can end at the end of a mapping. Only load full blocks
    // that fit in the input, then check the remaining bytes individually.
    while (len - i >= 16) {
        const ByteVector bytes = reinterpret_cast<const UnalignedBytes*>(data + i)->value;
        const auto special = (bytes == uint8_t('"')) | (bytes == uint8_t('\\')) | (bytes < uint8_t(32));
        const unsigned mask = __builtin_ia32_pmovmskb128(reinterpret_cast<MaskVector>(special));
        if (mask != 0) {
            return i + __builtin_ctz(mask);
        }
        i += 16;
    }
#endif
    while (i < len) {
        const uint8_t c = data[i];
        if (c == '"' || c == '\\' || c < 32) {
            break;
        }
        ++i;
    }
    return i;
}

extern "C" bool baf_json_key_eq(uint64_t addr, BafString key) {
    return __builtin_memcmp(reinterpret_cast<const void*>(addr), key.data, key.len) == 0;
}
