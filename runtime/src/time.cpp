#include "baf_runtime.h"
#include "sys_internal.hpp"
#include "thread_internal.hpp"

#include <cerrno>
#include <cstdint>
#include <sys/syscall.h>
#include <time.h>

extern "C" {

int64_t baf_time_realtime_ns(void) {
    struct timespec ts{};
    if (__builtin_expect(baf_vdso_clock_gettime == nullptr ||
                         baf_vdso_clock_gettime(CLOCK_REALTIME, &ts) != 0, 0)) {
        (void)baf_sys_detail::syscall(SYS_clock_gettime, CLOCK_REALTIME,
                                      reinterpret_cast<uint64_t>(&ts));
    }
    return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + static_cast<int64_t>(ts.tv_nsec);
}

void baf_time_sleep_ns(int64_t ns) {
    if (ns <= 0) {
        return;
    }
    if (baf_rt_threaded) {
        baf_thread_detail::task_sleep_ns(ns);
        return;
    }
    struct timespec req{};
    struct timespec rem{};
    req.tv_sec = ns / 1000000000LL;
    req.tv_nsec = ns % 1000000000LL;

    for (;;) {
        const int64_t rc = baf_sys_detail::syscall(
            SYS_nanosleep, reinterpret_cast<uint64_t>(&req), reinterpret_cast<uint64_t>(&rem));
        if (rc == -EINTR) {
            req = rem;
            continue;
        }
        break;
    }
}

} // extern "C"
