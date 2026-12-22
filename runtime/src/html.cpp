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

// Scans for bytes that require escaping in HTML text nodes: '<', '>', '&'.
extern "C" int64_t baf_html_scan_text(uint64_t addr, int64_t len) {
    const auto* data = reinterpret_cast<const uint8_t*>(addr);
    int64_t i = 0;
#if defined(__x86_64__)
    while (len - i >= 16) {
        const ByteVector b = reinterpret_cast<const UnalignedBytes*>(data + i)->value;
        const auto special = (b == uint8_t('<')) | (b == uint8_t('>')) | (b == uint8_t('&'));
        const unsigned mask = __builtin_ia32_pmovmskb128(reinterpret_cast<MaskVector>(special));
        if (mask != 0) {
            return i + __builtin_ctz(mask);
        }
        i += 16;
    }
#endif
    while (i < len) {
        const uint8_t c = data[i];
        if (c == '<' || c == '>' || c == '&') {
            break;
        }
        ++i;
    }
    return i;
}

// Scans for bytes that require escaping in HTML quoted attributes or RCDATA:
// '<', '>', '&', '"', '\'', and NUL.
extern "C" int64_t baf_html_scan_attr(uint64_t addr, int64_t len) {
    const auto* data = reinterpret_cast<const uint8_t*>(addr);
    int64_t i = 0;
#if defined(__x86_64__)
    while (len - i >= 16) {
        const ByteVector b = reinterpret_cast<const UnalignedBytes*>(data + i)->value;
        const auto special = (b == uint8_t('<')) | (b == uint8_t('>')) | (b == uint8_t('&')) |
                             (b == uint8_t('"')) | (b == uint8_t('\'')) | (b == uint8_t(0));
        const unsigned mask = __builtin_ia32_pmovmskb128(reinterpret_cast<MaskVector>(special));
        if (mask != 0) {
            return i + __builtin_ctz(mask);
        }
        i += 16;
    }
#endif
    while (i < len) {
        const uint8_t c = data[i];
        if (c == '<' || c == '>' || c == '&' || c == '"' || c == '\'' || c == 0) {
            break;
        }
        ++i;
    }
    return i;
}

// Scans for bytes that require escaping in JS string literals:
// controls (< 32), '"', '\'', '\\', '<', '>', '/', '=', '&', '+', '`', and 0xe2
// (lead byte of U+2028/U+2029).
extern "C" int64_t baf_html_scan_js_str(uint64_t addr, int64_t len) {
    const auto* data = reinterpret_cast<const uint8_t*>(addr);
    int64_t i = 0;
#if defined(__x86_64__)
    while (len - i >= 16) {
        const ByteVector b = reinterpret_cast<const UnalignedBytes*>(data + i)->value;
        const auto special = (b < uint8_t(32)) | (b == uint8_t('"')) | (b == uint8_t('\'')) |
                             (b == uint8_t('\\')) | (b == uint8_t('<')) | (b == uint8_t('>')) |
                             (b == uint8_t('/')) | (b == uint8_t('&')) | (b == uint8_t('=')) |
                             (b == uint8_t('+')) | (b == uint8_t('`')) | (b == uint8_t(0xe2)) |
                             (b == uint8_t(0x7f));
        const unsigned mask = __builtin_ia32_pmovmskb128(reinterpret_cast<MaskVector>(special));
        if (mask != 0) {
            return i + __builtin_ctz(mask);
        }
        i += 16;
    }
#endif
    while (i < len) {
        const uint8_t c = data[i];
        if (c < 32 || c == '"' || c == '\'' || c == '\\' || c == '<' || c == '>' ||
            c == '/' || c == '&' || c == '=' || c == '+' || c == '`' || c == 0xe2 || c == 0x7f) {
            break;
        }
        ++i;
    }
    return i;
}

// Lookup table for RFC 3986 unreserved URL bytes (A-Z, a-z, 0-9, '-', '_', '.', '~').
static constexpr uint8_t kUrlUnreserved[256] = {
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 0, // '-', '.'
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, // '0'-'9'
    0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, // 'A'-'O'
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 1, // 'P'-'Z', '_'
    0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, // 'a'-'o'
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 1, 0, // 'p'-'z', '~'
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
};

// Scans for the first byte that is not an RFC 3986 unreserved character.
extern "C" int64_t baf_html_scan_url_query(uint64_t addr, int64_t len) {
    const auto* data = reinterpret_cast<const uint8_t*>(addr);
    int64_t i = 0;
    while (i < len && kUrlUnreserved[data[i]]) {
        ++i;
    }
    return i;
}

// Scans for bytes that require escaping in normalized HTML URL attributes:
// <= ' ', '"', '\'', '<', '>', '`', '\\', '&', and 0x7f.
extern "C" int64_t baf_html_scan_url_norm(uint64_t addr, int64_t len) {
    const auto* data = reinterpret_cast<const uint8_t*>(addr);
    int64_t i = 0;
#if defined(__x86_64__)
    while (len - i >= 16) {
        const ByteVector b = reinterpret_cast<const UnalignedBytes*>(data + i)->value;
        const auto special = (b <= uint8_t(' ')) | (b == uint8_t('"')) | (b == uint8_t('\'')) |
                             (b == uint8_t('<')) | (b == uint8_t('>')) | (b == uint8_t('`')) |
                             (b == uint8_t('\\')) | (b == uint8_t('&')) | (b == uint8_t(0x7f));
        const unsigned mask = __builtin_ia32_pmovmskb128(reinterpret_cast<MaskVector>(special));
        if (mask != 0) {
            return i + __builtin_ctz(mask);
        }
        i += 16;
    }
#endif
    while (i < len) {
        const uint8_t c = data[i];
        if (c <= ' ' || c == '"' || c == '\'' || c == '<' || c == '>' ||
            c == '`' || c == '\\' || c == '&' || c == 0x7f) {
            break;
        }
        ++i;
    }
    return i;
}

// Fast HTML text escape loop written directly into a pre-sized destination
// buffer of capacity at least len * 5 bytes starting at dst. Returns bytes written.
extern "C" int64_t baf_html_escape_text_into(uint64_t dst_addr, uint64_t src_addr, int64_t len) {
    auto* dst = reinterpret_cast<uint8_t*>(dst_addr);
    const auto* src = reinterpret_cast<const uint8_t*>(src_addr);
    int64_t out = 0;
    int64_t i = 0;
    while (i < len) {
        const uint8_t c = src[i++];
        if (c == '<') {
            dst[out++] = '&';
            dst[out++] = 'l';
            dst[out++] = 't';
            dst[out++] = ';';
        } else if (c == '>') {
            dst[out++] = '&';
            dst[out++] = 'g';
            dst[out++] = 't';
            dst[out++] = ';';
        } else if (c == '&') {
            dst[out++] = '&';
            dst[out++] = 'a';
            dst[out++] = 'm';
            dst[out++] = 'p';
            dst[out++] = ';';
        } else {
            dst[out++] = c;
        }
    }
    return out;
}

// Fast HTML attribute escape loop written directly into a pre-sized destination
// buffer of capacity at least len * 5 bytes starting at dst. Returns bytes written.
extern "C" int64_t baf_html_escape_attr_into(uint64_t dst_addr, uint64_t src_addr, int64_t len) {
    auto* dst = reinterpret_cast<uint8_t*>(dst_addr);
    const auto* src = reinterpret_cast<const uint8_t*>(src_addr);
    int64_t out = 0;
    int64_t i = 0;
    while (i < len) {
        const uint8_t c = src[i++];
        switch (c) {
        case '<':
            dst[out++] = '&'; dst[out++] = 'l'; dst[out++] = 't'; dst[out++] = ';';
            break;
        case '>':
            dst[out++] = '&'; dst[out++] = 'g'; dst[out++] = 't'; dst[out++] = ';';
            break;
        case '&':
            dst[out++] = '&'; dst[out++] = 'a'; dst[out++] = 'm'; dst[out++] = 'p'; dst[out++] = ';';
            break;
        case '"':
            dst[out++] = '&'; dst[out++] = '#'; dst[out++] = '3'; dst[out++] = '4'; dst[out++] = ';';
            break;
        case '\'':
            dst[out++] = '&'; dst[out++] = '#'; dst[out++] = '3'; dst[out++] = '9'; dst[out++] = ';';
            break;
        case 0:
            // Replace NUL with U+FFFD replacement character (EF BF BD) per HTML5.
            dst[out++] = 0xef; dst[out++] = 0xbf; dst[out++] = 0xbd;
            break;
        default:
            dst[out++] = c;
            break;
        }
    }
    return out;
}
