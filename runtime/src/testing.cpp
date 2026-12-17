#include "baf_runtime.h"
#include "sys_internal.hpp"

#include <cstdint>
#include <fcntl.h>
#include <sys/syscall.h>

namespace {

int64_t g_results_fd = -1;
int64_t g_passed_tests = 0;
int64_t g_failed_tests = 0;
bool g_current_failed = false;

void write_cstr(const char* s, int fd = 1) {
    int64_t len = 0;
    while (s[len] != '\0') {
        ++len;
    }
    if (len > 0) {
        (void)baf_sys_write(fd, s, len);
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

void baf_rt_test_begin(int64_t results_fd) {
    g_results_fd = results_fd;
    if (g_results_fd >= 0) {
        // Keep the driver's result descriptor out of programs spawned by tests.
        (void)baf_sys_detail::syscall(SYS_fcntl, g_results_fd, F_SETFD, FD_CLOEXEC);
    }
    g_passed_tests = 0;
    g_failed_tests = 0;
    g_current_failed = false;
}

void baf_rt_test_start(const char*) {
    g_current_failed = false;
}

void baf_rt_test_fail(BafString msg) {
    g_current_failed = true;
    if (msg.data != nullptr && msg.len > 0) {
        write_cstr("    ", 2);
        (void)baf_sys_write(2, msg.data, msg.len);
        write_cstr("\n", 2);
    }
}

void baf_rt_test_end(const char* name, bool failed) {
    const bool eff_failed = failed || g_current_failed;
    if (eff_failed) {
        ++g_failed_tests;
    } else {
        ++g_passed_tests;
    }
    write_cstr(eff_failed ? "✗ " : "✓ ");
    write_cstr(name != nullptr ? name : "<unknown>");
    write_cstr("\n");

    if (g_results_fd >= 0) {
        const char result = eff_failed ? 'F' : 'P';
        if (baf_sys_write(g_results_fd, &result, sizeof(result)) != sizeof(result)) {
            write_cstr("could not report test result\n", 2);
            baf_sys_exit(1);
        }
    }
}

bool baf_rt_test_current_failed(void) {
    return g_current_failed;
}

int32_t baf_rt_test_summary(void) {
    if (g_results_fd >= 0) return 0;

    write_i64(g_passed_tests);
    write_cstr(" passed, ");
    write_i64(g_failed_tests);
    write_cstr(" failed\n");
    return g_failed_tests > 0 ? 1 : 0;
}

} // extern "C"
