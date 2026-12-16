#include "baf_runtime.h"

#include <cstdint>

namespace {

int64_t g_total_tests = 0;
int64_t g_passed_tests = 0;
int64_t g_failed_tests = 0;
bool g_current_failed = false;

void write_cstr(const char* s) {
    int64_t len = 0;
    while (s[len] != '\0') {
        ++len;
    }
    if (len > 0) {
        (void)baf_sys_write(1, s, len);
    }
}

void write_i64(int64_t v) {
    char buf[32];
    int pos = 32;
    bool neg = v < 0;
    uint64_t mag = neg ? (static_cast<uint64_t>(-(v + 1)) + 1ULL) : static_cast<uint64_t>(v);
    do {
        buf[--pos] = static_cast<char>('0' + (mag % 10));
        mag /= 10;
    } while (mag > 0);
    if (neg) {
        buf[--pos] = '-';
    }
    (void)baf_sys_write(1, buf + pos, 32 - pos);
}

} // namespace

extern "C" {

void baf_rt_test_begin(int64_t total) {
    g_total_tests = total;
    g_passed_tests = 0;
    g_failed_tests = 0;
    g_current_failed = false;
}

void baf_rt_test_start(const char* name) {
    g_current_failed = false;
    write_cstr("=== RUN   ");
    write_cstr(name != nullptr ? name : "<unknown>");
    write_cstr("\n");
}

void baf_rt_test_fail(BafString msg) {
    g_current_failed = true;
    if (msg.data != nullptr && msg.len > 0) {
        write_cstr("    FAIL: ");
        (void)baf_sys_write(1, msg.data, msg.len);
        write_cstr("\n");
    } else {
        write_cstr("    FAIL\n");
    }
}

void baf_rt_test_end(const char* name, bool failed) {
    const bool eff_failed = failed || g_current_failed;
    if (eff_failed) {
        ++g_failed_tests;
        write_cstr("--- FAIL: ");
    } else {
        ++g_passed_tests;
        write_cstr("--- PASS: ");
    }
    write_cstr(name != nullptr ? name : "<unknown>");
    write_cstr("\n");
}

bool baf_rt_test_current_failed(void) {
    return g_current_failed;
}

int32_t baf_rt_test_summary(void) {
    if (g_failed_tests > 0) {
        write_cstr("FAIL (");
        write_i64(g_passed_tests);
        write_cstr("/");
        write_i64(g_total_tests);
        write_cstr(" passed, ");
        write_i64(g_failed_tests);
        write_cstr(" failed)\n");
        return 1;
    }
    write_cstr("PASS (");
    write_i64(g_passed_tests);
    write_cstr("/");
    write_i64(g_total_tests);
    write_cstr(" tests passed)\n");
    return 0;
}

} // extern "C"
