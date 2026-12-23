#pragma once

#include "ast/ast.hpp"
#include "driver/project.hpp"

#include <array>
#include <cstdint>
#include <expected>
#include <string>
#include <unordered_map>
#include <vector>

namespace baf_lang {

enum class EntryMode {
    Main,
    Test,
    Benchmark,
};

enum class SourceKind {
    Ordinary,
    Test,
    Benchmark,
};

struct LoadedFile {
    std::string path;
    File ast;
    SourceKind kind = SourceKind::Ordinary;
    std::array<uint8_t, 32> source_hash{};
    // The path that source locations show: the package's import path and the file name.
    std::string source_path;
};

struct LoadedPackage {
    size_t id = 0;
    std::string std_package_path;
    std::string name;
    std::string dir;
    std::vector<LoadedFile> files;
    // Per-file import alias -> imported package id
    std::unordered_map<const File*, std::unordered_map<std::string, size_t>> file_imports;
};

struct Program {
    std::vector<LoadedPackage> packages; // Topologically ordered, dependencies first
    size_t root_pkg_id = 0;
    EntryMode entry_mode = EntryMode::Main;
    BuildSettings build; // from the baf.toml of the project being built
    GcSettings gc;       // likewise
    LinkSettings link;   // likewise
    std::string output_name; // Default executable name: project name, package directory or file stem

    // Reports whether the program links std/runtime compiled on its own,
    // unless it is the runtime, such as when testing that.
    [[nodiscard]] bool has_prebuilt_runtime() const {
        return packages[root_pkg_id].std_package_path != "runtime";
    }
};

using SourceOverlays = std::unordered_map<std::string, std::string>;

class ProgramLoader {
public:
    [[nodiscard]] static std::expected<std::vector<std::string>, std::string> discover_test_packages(
        const std::string& directory, EntryMode entry_mode);
    [[nodiscard]] static std::expected<Program, std::string> load_entry(
        const std::string& entry_path, EntryMode entry_mode, const SourceOverlays* overlays = nullptr,
        bool include_runtime = false);
};

} // namespace baf_lang
