#pragma once

#include "codegen/llvm_codegen.hpp"

#include <expected>
#include <optional>
#include <string>
#include <vector>

namespace baf_lang {

struct CompileOptions {
    std::string input_path;
    std::string output_path;
    BuildProfile profile = BuildProfile::Debug;
    std::string target_cpu = "generic";
    bool emit_ir = false;
    bool report_escapes = false;
    bool check_only = false;
    bool recursive = true;
    // baf build --strip / --no-strip; unset uses [build] strip from baf.toml.
    std::optional<bool> strip;
    EntryMode entry_mode = EntryMode::Main;
    int test_results_fd = -1;
    std::vector<std::string> program_args;
};

[[nodiscard]] std::expected<std::string, std::string> compile_source_to_ir(
    std::string_view source, std::string_view filename, BuildProfile profile,
    std::string_view std_package_path = {});

[[nodiscard]] std::expected<void, std::string> compile_file(const CompileOptions& opts);
[[nodiscard]] std::expected<std::string, std::string> check_editor_file(
    const CompileOptions& opts, std::string_view overlay_json, bool hover_info = false);
[[nodiscard]] std::expected<int, std::string> run_file(const CompileOptions& opts);
[[nodiscard]] std::expected<int, std::string> test_package(const CompileOptions& opts);
[[nodiscard]] std::expected<int, std::string> bench_package(const CompileOptions& opts);

} // namespace baf_lang
