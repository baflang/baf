// Parsing for the collector's settings: BAF_GC_GOAL and BAF_MEMORY_LIMIT in the
// environment, which override the [gc] table that baf.toml compiled in.

#include "gc_internal.hpp"

namespace baf_gc_detail {

int64_t read_env(const char* key, char* out, int64_t cap) {
    int64_t key_len = 0;
    while (key[key_len] != '\0') {
        ++key_len;
    }
    const int64_t envc = baf_os_envc();
    int64_t found = -1;
    for (int64_t i = 0; i < envc; ++i) {
        uint8_t entry[256];
        const int64_t n = baf_os_env_copy(i, entry, sizeof(entry));
        if (n <= key_len || entry[key_len] != '=') {
            continue;
        }
        bool match = true;
        for (int64_t k = 0; k < key_len && match; ++k) {
            match = entry[k] == static_cast<uint8_t>(key[k]);
        }
        if (!match) {
            continue;
        }
        const int64_t value_len = n - key_len - 1;
        if (value_len >= cap || n > static_cast<int64_t>(sizeof(entry))) {
            found = -2; // Too long to be valid.
            continue;
        }
        for (int64_t k = 0; k < value_len; ++k) {
            out[k] = static_cast<char>(entry[key_len + 1 + k]);
        }
        out[value_len] = '\0';
        found = value_len;
    }
    return found;
}

namespace {

bool equals(const char* a, const char* b) {
    while (*a != '\0' && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

bool parse_digits(const char*& s, uint64_t* out) {
    if (*s < '0' || *s > '9') {
        return false;
    }
    uint64_t v = 0;
    while (*s >= '0' && *s <= '9') {
        const uint64_t digit = static_cast<uint64_t>(*s - '0');
        if (v > (UINT64_MAX - digit) / 10) {
            return false;
        }
        v = v * 10 + digit;
        ++s;
    }
    *out = v;
    return true;
}

} // namespace

bool parse_goal_percent(const char* s, int64_t* out) {
    if (equals(s, "off")) {
        *out = kGoalOff;
        return true;
    }
    uint64_t v = 0;
    if (!parse_digits(s, &v) || *s != '\0' || v > 1000000) {
        return false;
    }
    *out = static_cast<int64_t>(v);
    return true;
}

bool parse_byte_size(const char* s, uint64_t* out) {
    if (equals(s, "off")) {
        *out = 0;
        return true;
    }
    uint64_t v = 0;
    if (!parse_digits(s, &v)) {
        return false;
    }
    struct Unit {
        const char* suffix;
        uint64_t scale;
    };
    static constexpr Unit kUnits[] = {
        {"", 1},
        {"B", 1},
        {"KiB", 1ULL << 10},
        {"MiB", 1ULL << 20},
        {"GiB", 1ULL << 30},
        {"TiB", 1ULL << 40},
        {"KB", 1000ULL},
        {"MB", 1000ULL * 1000},
        {"GB", 1000ULL * 1000 * 1000},
        {"TB", 1000ULL * 1000 * 1000 * 1000},
    };
    for (const Unit& unit : kUnits) {
        if (equals(s, unit.suffix)) {
            if (v > INT64_MAX / unit.scale) {
                return false;
            }
            *out = v * unit.scale;
            return true;
        }
    }
    return false;
}

void warn_setting(const char* key, const char* value) {
    const auto put = [](const char* text) {
        int64_t len = 0;
        while (text[len] != '\0') {
            ++len;
        }
        (void)baf_sys_write(2, text, len);
    };
    put("baf: ignoring ");
    put(key);
    put("=");
    put(value);
    put(": ");
    put(equals(key, "BAF_GC_GOAL") ? "expected a percentage or 'off'\n"
                                   : "expected a size such as 512MiB, or 'off'\n");
}

} // namespace baf_gc_detail
