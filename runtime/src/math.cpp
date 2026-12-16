#include "baf_runtime.h"

extern "C" double baf_math_sqrt(double x) {
    return __builtin_sqrt(x);
}
