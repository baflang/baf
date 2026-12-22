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

    // Debug builds write a second object, runtime_obj_path, which must also be linked.
    [[nodiscard]] std::expected<void, std::string> emit_object(
        const File& file, const SemaResult& sema, std::string_view module_name,
        const std::string& obj_path, const std::string& runtime_obj_path);

    [[nodiscard]] std::expected<void, std::string> emit_object(
        const Program& prog, const SemaResult& sema, std::string_view module_name,
        const std::string& obj_path, const std::string& runtime_obj_path, int test_results_fd = -1);

private:
    DiagnosticEngine& diag_;
    BuildProfile profile_;
    bool report_escapes_;
    std::string target_cpu_;
};

} // namespace baf_lang
