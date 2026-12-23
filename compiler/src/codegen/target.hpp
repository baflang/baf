#pragma once

#include <cstdlib>
#include <string>

#include <llvm/TargetParser/Host.h>

// The target triple that programs are built for. BAF_TARGET overrides it, to
// test the code for one architecture on another through an emulator.
inline std::string target_triple_name() {
    const char* name = std::getenv("BAF_TARGET");
    return name && *name ? name : llvm::sys::getDefaultTargetTriple();
}
