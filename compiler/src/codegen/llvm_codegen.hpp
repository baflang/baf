#pragma once

#include "ast/ast.hpp"
#include "diag/diagnostic.hpp"
#include "driver/loader.hpp"
#include "sema/typechecker.hpp"

#include <expected>
#include <string>
#include <string_view>

namespace baf_lang {

enum class BuildProfile {
    Debug,
    Optimized,
};

class LLVMCodegen {
public:
    LLVMCodegen(DiagnosticEngine& diag, BuildProfile profile, bool report_escapes = false,
                std::string_view target_cpu = "generic");

    [[nodiscard]] std::expected<void, std::string> report_escapes(
        const Program& prog, const SemaResult& sema, std::string_view module_name);

    [[nodiscard]] std::expected<std::string, std::string> emit_ir(
        const File& file, const SemaResult& sema, std::string_view module_name);

    [[nodiscard]] std::expected<std::string, std::string> emit_ir(
        const Program& prog, const SemaResult& sema, std::string_view module_name);

    // An optimized program can inline functions of runtime_bitcode, from emit_runtime.
    [[nodiscard]] std::expected<void, std::string> emit_object(
        const Program& prog, const SemaResult& sema, std::string_view module_name,
        const std::string& obj_path, std::string_view runtime_bitcode, int test_results_fd = -1);

    // Compiles std/runtime, the root package of prog, for use by all programs.
    [[nodiscard]] std::expected<void, std::string> emit_runtime(
        const Program& prog, const SemaResult& sema, const std::string& obj_path, const std::string& bitcode_path);

private:
    DiagnosticEngine& diag_;
    BuildProfile profile_;
    bool report_escapes_;
    std::string target_cpu_;
};

} // namespace baf_lang
