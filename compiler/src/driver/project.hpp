#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace baf_lang {

// The [build] table. Only the root project's applies: dependencies are
// compiled into the root project's binary.
struct BuildSettings {
    bool strip = false; // baf build leaves out debug info (and so panic stack traces)
};

// The [gc] table: defaults the compiled program starts with. BAF_GC_GOAL and
// BAF_MEMORY_LIMIT in its environment override them.
struct GcSettings {
    static constexpr int64_t kGoalUnset = -2;
    static constexpr int64_t kGoalOff = -1;
    int64_t goal_percent = kGoalUnset; // Heap growth over the live heap between cycles, in percent.
    int64_t memory_limit = 0;          // Soft cap on committed heap bytes; 0 for none.
};

// The [link] table: how to link the libraries that `extern "name" fn` functions come from.
struct LinkSettings {
    bool is_static = false;
    std::vector<std::string> search; // directories searched before the system's
    // The linker inputs for a library: names (for -l) or paths. Others link as -l<library>.
    std::map<std::string, std::vector<std::string>> libraries;
};

struct ProjectManifest {
    std::filesystem::path root;
    std::string name;
    std::map<std::string, std::string> dependencies;
    BuildSettings build;
    GcSettings gc;
    std::string baf_version;
    LinkSettings link;

    [[nodiscard]] std::expected<void, std::string> check_project_directory(
        const std::filesystem::path& dir) const;
};

[[nodiscard]] std::expected<void, std::string> create_project(std::string_view name);

// Validates a manifest's `baf` version ("major.minor.patch") and enforces
// `current >= required`, skipping the comparison when `current` is 0.0.0.
[[nodiscard]] std::expected<void, std::string> check_baf_version(
    std::string_view required, std::string_view current);

struct ResolvedPackage {
    std::filesystem::path dir;
    const ProjectManifest* manifest; // Null for standard-library packages.
};

class Project {
public:
    [[nodiscard]] static std::expected<Project, std::string> load();
    [[nodiscard]] const ProjectManifest& manifest() const { return manifest_; }
    [[nodiscard]] std::expected<ResolvedPackage, std::string> resolve_import(
        std::string_view import_path, const ProjectManifest* from);
    [[nodiscard]] std::string standard_package_path(const std::filesystem::path& dir) const;

private:
    Project(ProjectManifest manifest, std::filesystem::path std_dir);
    [[nodiscard]] std::expected<const ProjectManifest*, std::string> load_dependency(
        std::string_view name, std::string_view revision);

    ProjectManifest manifest_;
    std::filesystem::path std_dir_;
    std::map<std::filesystem::path, ProjectManifest> dependency_manifests_;
};

} // namespace baf_lang
