#pragma once

#include <cstdint>

struct timespec;

extern "C" {
using BafClockGettimeFn = int (*)(int, struct timespec*);
extern BafClockGettimeFn baf_vdso_clock_gettime;
extern uint64_t baf_auxv_hwcap;
}

namespace baf_sys_detail {

int64_t syscall(int64_t number, uint64_t a1, uint64_t a2 = 0, uint64_t a3 = 0,
                uint64_t a4 = 0, uint64_t a5 = 0, uint64_t a6 = 0);

} // namespace baf_sys_detail
