#pragma once

#include <cstdint>

namespace baf_sys_detail {

int64_t syscall(int64_t number, uint64_t a1, uint64_t a2 = 0, uint64_t a3 = 0,
                uint64_t a4 = 0, uint64_t a5 = 0, uint64_t a6 = 0);

} // namespace baf_sys_detail
