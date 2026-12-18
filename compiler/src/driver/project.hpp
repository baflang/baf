#pragma once

#include <expected>
#include <filesystem>
#include <map>
#include <string>
#include <string_view>

namespace baf_lang {

// The [build] table. Only the root project's applies: dependencies are
// compiled into the root project's binary.
struct BuildSettings {
    bool strip = false; // baf build leaves out debug info (and so panic stack traces)
};

struct ProjectManifest {
    std::filesystem::path root;
    std::string name;
    std::map<std::string, std::string> dependencies;
    BuildSettings build;

    [[nodiscard]] std::expected<void, std::string> check_project_directory(
        const std::filesystem::path& dir) const;
};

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
