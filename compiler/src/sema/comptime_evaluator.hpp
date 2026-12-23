#pragma once

#include "sema/typechecker.hpp"

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace baf_lang::sema_detail {

struct ComptimeFrame {
    const FuncDecl* func = nullptr;
    SourceSpan span; // where in func it was
};

struct ComptimeResult {
    std::optional<ConstVal> value;
    // Why there is no value. Empty if an error reported earlier explains it.
    std::string error;
    bool panicked = false;
    // The calls that were active, innermost first. Empty for an error outside every function.
    std::vector<ComptimeFrame> frames;
};

// Makes sure that a function's body is checked, so that it can run. Returns what stops it from
// running, if anything: an empty string after an error that was reported.
using PrepareFunc = std::function<std::optional<std::string>(const FuncDecl&)>;

// Runs the checked expression expr as a program would, and returns its value. The run has memory of
// its own, so nothing it does is seen by another run or by the program.
ComptimeResult evaluate_at_comptime(const Expr& expr, const SemaResult& res, const PrepareFunc& prepare);

// Whether evaluate_at_comptime can run this call, apart from what the called function does.
bool is_comptime_call(const ResolvedCall& call);

// The name a call is written with, for messages.
std::string_view called_name(const CallExpr& call);

} // namespace baf_lang::sema_detail
