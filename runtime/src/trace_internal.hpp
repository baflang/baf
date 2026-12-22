#pragma once

#include <cstdint>

namespace baf_trace_detail {

// Prints the stack trace of a fault: the faulting instruction pc, then the
// callers found from frame pointer fp.
void print_trace_from(uintptr_t pc, uintptr_t fp);

} // namespace baf_trace_detail
