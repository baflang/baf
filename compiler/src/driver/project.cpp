#include "driver/project.hpp"

#include <algorithm>
#include <cerrno>
#include <compare>
#include <cstdlib>
#include <format>
#include <fstream>
#include <initializer_list>
#include <optional>
#include <ranges>
#include <vector>

#include <llvm/ADT/StringExtras.h>
#include <llvm/Support/Program.h>
#include <llvm/Support/SHA256.h>
#include <toml++/toml.hpp>

namespace fs = std::filesystem;

namespace baf_lang {

namespace {

constexpr std::string_view manifest_name = "baf.toml";

fs::path resolve_std_dir(const fs::path& project_root) {
    if (const char* env = std::getenv("BAF_STD_DIR"); env != nullptr && *env != '\0') {
        return env;
    }
    std::error_code ec;
#ifdef BAF_DEFAULT_STD_DIR
    const fs::path source_std_dir = BAF_DEFAULT_STD_DIR;
    // Use the same standard library for explicit paths and imports in the source checkout.
    if (fs::equivalent(project_root, source_std_dir.parent_path(), ec) && fs::is_directory(source_std_dir, ec)) {
        return source_std_dir;
    }
#endif
    fs::path exe_path = fs::read_symlink("/proc/self/exe", ec);
    if (!ec) {
        const auto exe_dir = exe_path.parent_path();
        for (const auto& candidate : {exe_dir / "std", exe_dir / ".." / "share" / "baf" / "std"}) {
            if (fs::is_directory(candidate, ec)) return candidate;
        }
    }
#ifdef BAF_DEFAULT_STD_DIR
    return source_std_dir;
#else
    return "std";
#endif
}

bool is_path_letter_or_digit(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

bool is_package_path(std::string_view path) {
    if (path.empty() || path.ends_with('/')) return false;
    for (const auto part : path | std::views::split('/')) {
        if (part.empty() || part.front() == '.' || part.back() == '.' ||
            !std::ranges::all_of(part, [](char c) {
                return is_path_letter_or_digit(c) || c == '_' || c == '-' || c == '.' || c == '~';
            })) {
            return false;
        }
    }
    return !path.starts_with('-');
}

std::expected<void, std::string> write_project_file(const fs::path& path, std::string_view contents) {
    std::ofstream file(path, std::ios::noreplace);
    if (!file) {
        return std::unexpected(std::format("cannot create '{}'", path.string()));
    }
    file << contents;
    file.close();
    if (!file) {
        std::error_code ec;
        fs::remove(path, ec);
        return std::unexpected(std::format("cannot write '{}'", path.string()));
    }
    return {};
}

std::string_view first_component(std::string_view path) {
    return path.substr(0, path.find('/'));
}

std::string_view last_component(std::string_view path) {
    const auto slash = path.rfind('/');
    return slash == path.npos ? path : path.substr(slash + 1);
}

bool matches_prefix(std::string_view path, std::string_view prefix) {
    return path == prefix || (path.starts_with(prefix) && path[prefix.size()] == '/');
}

bool is_dependency_path(std::string_view path) {
    return path.contains('/') && is_package_path(path) &&
        std::ranges::all_of(first_component(path), [](char c) {
            return is_path_letter_or_digit(c) || c == '.' || c == '-';
        });
}

bool is_git_ref(std::string_view ref) {
    if (ref.empty() || ref.ends_with('.') || ref.contains("..") || ref.contains("@{") ||
        ref.find_first_of("~^:?*[\\") != ref.npos ||
        std::ranges::any_of(ref, [](unsigned char c) { return c <= ' ' || c == 127; })) {
        return false;
    }
    return !ref.ends_with('/') && std::ranges::all_of(ref | std::views::split('/'), [](const auto part) {
        const std::string_view component(part.begin(), part.end());
        return !component.empty() && !component.starts_with('.') && !component.ends_with(".lock");
    });
}

std::optional<int64_t> parse_gc_goal(const toml::node& value) {
    if (const auto text = value.value_exact<std::string>()) {
        if (*text == "off") return GcSettings::kGoalOff;
        return std::nullopt;
    }
    const auto pct = value.value_exact<int64_t>();
    if (!pct || *pct < 0 || *pct > 1000000) return std::nullopt;
    return *pct;
}

// A byte count, or a string with a binary (KiB..TiB) or decimal (KB..TB) unit.
std::optional<int64_t> parse_memory_limit(const toml::node& value) {
    if (const auto bytes = value.value_exact<int64_t>()) {
        if (*bytes < 0) return std::nullopt;
        return *bytes;
    }
    const auto text = value.value_exact<std::string>();
    if (!text) return std::nullopt;
    if (*text == "off") return 0;
    std::string_view rest = *text;
    uint64_t number = 0;
    size_t digits = 0;
    while (digits < rest.size() && rest[digits] >= '0' && rest[digits] <= '9') {
        if (number > (static_cast<uint64_t>(INT64_MAX) - 9) / 10) return std::nullopt;
        number = number * 10 + static_cast<uint64_t>(rest[digits] - '0');
        ++digits;
    }
    if (digits == 0) return std::nullopt;
    rest.remove_prefix(digits);
    static constexpr std::pair<std::string_view, uint64_t> units[] = {
        {"", 1}, {"B", 1},
        {"KiB", 1ULL << 10}, {"MiB", 1ULL << 20}, {"GiB", 1ULL << 30}, {"TiB", 1ULL << 40},
        {"KB", 1000ULL}, {"MB", 1000ULL * 1000}, {"GB", 1000ULL * 1000 * 1000},
        {"TB", 1000ULL * 1000 * 1000 * 1000},
    };
    for (const auto& [unit, scale] : units) {
        if (rest == unit) {
            if (number > static_cast<uint64_t>(INT64_MAX) / scale) return std::nullopt;
            return static_cast<int64_t>(number * scale);
        }
    }
    return std::nullopt;
}

struct SemanticVersion {
    uint64_t major = 0;
    uint64_t minor = 0;
    uint64_t patch = 0;
    auto operator<=>(const SemanticVersion&) const = default;
};

std::optional<uint64_t> parse_version_part(std::string_view& rest) {
    if (rest.empty() || rest[0] < '0' || rest[0] > '9') return std::nullopt;
    if (rest[0] == '0' && rest.size() >= 2 && rest[1] >= '0' && rest[1] <= '9') return std::nullopt;
    uint64_t value = 0;
    size_t digits = 0;
    while (digits < rest.size() && rest[digits] >= '0' && rest[digits] <= '9') {
        const uint64_t digit = static_cast<uint64_t>(rest[digits] - '0');
        if (value > (UINT64_MAX - digit) / 10) return std::nullopt;
        value = value * 10 + digit;
        ++digits;
    }
    rest.remove_prefix(digits);
    return value;
}

std::optional<SemanticVersion> parse_semantic_version(std::string_view text, bool allow_prerelease) {
    std::string_view rest = text;
    const auto major = parse_version_part(rest);
    if (!major || !rest.starts_with('.')) return std::nullopt;
    rest.remove_prefix(1);
    const auto minor = parse_version_part(rest);
    if (!minor || !rest.starts_with('.')) return std::nullopt;
    rest.remove_prefix(1);
    const auto patch = parse_version_part(rest);
    if (!patch) return std::nullopt;
    if (!rest.empty()) {
        if (!allow_prerelease || !rest.starts_with('-') || rest.size() == 1) return std::nullopt;
        for (const char c : rest.substr(1)) {
            const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
                (c >= 'A' && c <= 'Z') || c == '.' || c == '-';
            if (!ok) return std::nullopt;
        }
    }
    return SemanticVersion{*major, *minor, *patch};
}

std::expected<ProjectManifest, std::string> read_manifest(const fs::path& root) {
    const auto path = (root / manifest_name).string();
    toml::table config;
    try {
        config = toml::parse_file(path);
    } catch (const toml::parse_error& error) {
        return std::unexpected(std::format("{}:{}:{}: error: {}", path,
            static_cast<unsigned>(error.source().begin.line),
            static_cast<unsigned>(error.source().begin.column), error.description()));
    }
    std::string baf_version;
    if (const auto it = config.find("baf"); it != config.end()) {
        const auto& [key, value] = *it;
        const auto location = std::format("{}:{}:{}: 'baf'", path,
            static_cast<unsigned>(key.source().begin.line),
            static_cast<unsigned>(key.source().begin.column));
        const auto version = value.value_exact<std::string>();
        if (!version) {
            return std::unexpected(std::format("{} must be a version such as \"0.2.5\"", location));
        }
        if (auto check = check_baf_version(*version, BAF_VERSION); !check) {
            return std::unexpected(std::format("{} {}", location, check.error()));
        }
        baf_version = *version;
    }
    const auto name = config["name"].value<std::string>();
    if (!name || !is_package_path(*name)) {
        return std::unexpected(std::format("{}: expected 'name' to be a valid package path", path));
    }

    ProjectManifest manifest{root, *name, {}, {}, {}, std::move(baf_version)};
    if (const auto* build = config.get("build")) {
        const auto* table = build->as_table();
        if (!table) return std::unexpected(std::format("{}: expected a [build] table", path));
        for (const auto& [key, value] : *table) {
            const auto location = std::format("{}:{}:{}: [build] '{}'", path,
                static_cast<unsigned>(key.source().begin.line), static_cast<unsigned>(key.source().begin.column),
                key.str());
            if (key.str() != "strip") return std::unexpected(std::format("{} is not a known setting", location));
            const auto strip = value.value<bool>();
            if (!strip || !value.is_boolean()) return std::unexpected(std::format("{} must be true or false", location));
            manifest.build.strip = *strip;
        }
    }
    if (const auto* link = config.get("link")) {
        const auto* table = link->as_table();
        if (!table) return std::unexpected(std::format("{}: expected a [link] table", path));
        const auto strings = [](const toml::node& node) -> std::optional<std::vector<std::string>> {
            const auto* array = node.as_array();
            if (!array) return std::nullopt;
            std::vector<std::string> out;
            for (const auto& item : *array) {
                const auto text = item.value_exact<std::string>();
                if (!text || text->empty()) return std::nullopt;
                out.push_back(*text);
            }
            return out;
        };
        for (const auto& [key, value] : *table) {
            const auto location = std::format("{}:{}:{}: [link] '{}'", path,
                static_cast<unsigned>(key.source().begin.line), static_cast<unsigned>(key.source().begin.column),
                key.str());
            if (key.str() == "static") {
                if (!value.is_boolean()) return std::unexpected(std::format("{} must be true or false", location));
                manifest.link.is_static = *value.value<bool>();
            } else if (key.str() == "search") {
                auto dirs = strings(value);
                if (!dirs) return std::unexpected(std::format("{} must be a list of directories", location));
                for (const auto& dir : *dirs) manifest.link.search.push_back((root / dir).string());
            } else if (key.str() == "libraries" && value.is_table()) {
                for (const auto& [name, inputs] : *value.as_table()) {
                    auto list = strings(inputs);
                    if (!list) {
                        return std::unexpected(std::format("{}: '{}' must be a list of library names or paths",
                                                           location, name.str()));
                    }
                    manifest.link.libraries.emplace(name.str(), std::move(*list));
                }
            } else {
                return std::unexpected(std::format("{} is not a known setting", location));
            }
        }
    }
    if (const auto* gc = config.get("gc")) {
        const auto* table = gc->as_table();
        if (!table) return std::unexpected(std::format("{}: expected a [gc] table", path));
        for (const auto& [key, value] : *table) {
            const auto location = std::format("{}:{}:{}: [gc] '{}'", path,
                static_cast<unsigned>(key.source().begin.line), static_cast<unsigned>(key.source().begin.column),
                key.str());
            if (key.str() == "goal") {
                const auto goal = parse_gc_goal(value);
                if (!goal) return std::unexpected(std::format("{} must be a percentage such as 100, or \"off\"", location));
                manifest.gc.goal_percent = *goal;
            } else if (key.str() == "memory_limit") {
                const auto limit = parse_memory_limit(value);
                if (!limit) {
                    return std::unexpected(std::format(
                        "{} must be a byte count or a size such as \"512MiB\" or \"2GB\", or \"off\"", location));
                }
                manifest.gc.memory_limit = *limit;
            } else {
                return std::unexpected(std::format("{} is not a known setting", location));
            }
        }
    }
    const auto* dependencies = config.get("dependencies");
    if (!dependencies) return manifest;
    const auto* table = dependencies->as_table();
    if (!table) return std::unexpected(std::format("{}: expected a [dependencies] table", path));

    for (const auto& [key, value] : *table) {
        const auto prefix = key.str();
        const auto location = std::format("{}:{}:{}: dependency '{}'", path,
            static_cast<unsigned>(key.source().begin.line), static_cast<unsigned>(key.source().begin.column), prefix);
        if (!is_dependency_path(prefix)) {
            return std::unexpected(std::format("{} must use a repository path such as 'example.com/acme/tools'", location));
        }
        if (prefix == *name) {
            return std::unexpected(std::format("{} has the same name as the project", location));
        }
        const auto revision = value.value<std::string>();
        if (!revision || !is_git_ref(*revision)) {
            return std::unexpected(std::format("{} must be a Git tag, branch, or full commit hash string", location));
        }
        manifest.dependencies.emplace(prefix, *revision);
    }
    return manifest;
}

bool under_root(const fs::path& relative) {
    return !relative.empty() && *relative.begin() != "..";
}

std::optional<fs::path> package_directory(const fs::path& root, std::string_view suffix) {
    std::error_code ec;
    auto target = suffix.empty() ? root : fs::weakly_canonical(root / suffix, ec);
    if (ec || !under_root(target.lexically_relative(root)) || !fs::is_directory(target, ec)) {
        return std::nullopt;
    }
    return target;
}

bool has_baf_files(const fs::path& dir) {
    std::error_code ec;
    const fs::directory_iterator end;
    for (fs::directory_iterator entry(dir, ec); entry != end; entry.increment(ec)) {
        if (entry->path().extension() == ".baf" && entry->is_regular_file(ec)) return true;
    }
    return false;
}

std::expected<ProjectManifest, std::string> read_dependency_manifest(const fs::path& root, std::string_view name) {
    std::error_code ec;
    if (!fs::is_regular_file(fs::symlink_status(root / manifest_name, ec))) {
        return std::unexpected(std::format("dependency '{}' needs a regular baf.toml at the repository root", name));
    }
    auto manifest = read_manifest(root);
    if (manifest && manifest->name != name) {
        return std::unexpected(std::format("dependency '{}' has name '{}' in {}", name, manifest->name,
                                           (root / manifest_name).string()));
    }
    return manifest;
}

std::expected<void, std::string> check_dependency_symlinks(const fs::path& root) {
    std::error_code ec;
    const auto git_dir = root / ".git";
    const fs::recursive_directory_iterator end;
    for (fs::recursive_directory_iterator entry(root, ec); !ec && entry != end; entry.increment(ec)) {
        const auto& path = entry->path();
        if (path == git_dir) {
            entry.disable_recursion_pending();
        } else if (entry->is_symlink(ec)) {
            const auto link = fs::read_symlink(path, ec);
            if (ec) break;
            const auto target = fs::weakly_canonical(path.parent_path() / link, ec);
            if (!ec && (link.is_absolute() || !under_root(target.lexically_relative(root)))) {
                return std::unexpected(std::format("symlink '{}' must use a relative path within the checkout",
                                                   path.lexically_relative(root).string()));
            }
        }
        if (ec) break;
    }
    if (ec) return std::unexpected(std::format("cannot inspect dependency checkout: {}", ec.message()));
    return {};
}

std::expected<ProjectManifest, std::string> fetch_dependency(
    const fs::path& checkout, std::string_view name, std::string_view revision) {
    const auto git = llvm::sys::findProgramByName("git");
    if (!git) return std::unexpected("Git is required to fetch dependencies");

    const auto cache = checkout.parent_path().parent_path();
    std::error_code ec;
    fs::create_directories(cache, ec);
    if (ec) return std::unexpected(std::format("cannot create '{}': {}", cache.string(), ec.message()));

    auto staging_name = (cache / "fetch-XXXXXX").string();
    if (!::mkdtemp(staging_name.data())) {
        const std::error_code error(errno, std::generic_category());
        return std::unexpected(std::format("cannot create temporary directory in '{}': {}", cache.string(),
                                           error.message()));
    }
    struct StagingDirectory {
        fs::path path;
        ~StagingDirectory() {
            std::error_code ignored;
            fs::remove_all(path, ignored);
        }
    } staging{staging_name};
    const auto repository = staging.path / checkout.filename();
    fs::create_directory(repository, ec);
    if (ec) return std::unexpected(std::format("cannot create '{}': {}", repository.string(), ec.message()));

    const auto git_dir = (repository / ".git").string();
    const auto work_tree = repository.string();
    auto run_git = [&](std::initializer_list<llvm::StringRef> command,
                       llvm::StringRef output = "") -> std::expected<void, std::string> {
        std::vector<llvm::StringRef> args{*git, "--git-dir", git_dir, "--work-tree", work_tree,
            "-C", work_tree, "-c", "core.hooksPath=/dev/null", "-c", "credential.interactive=false",
            "-c", "protocol.allow=never", "-c", "protocol.https.allow=always"};
        args.insert(args.end(), command.begin(), command.end());
        const std::optional<llvm::StringRef> redirects[] = {llvm::StringRef(""), output, std::nullopt};
        std::string error;
        const auto status = llvm::sys::ExecuteAndWait(*git, args, std::nullopt, redirects, 0, 0, &error);
        if (status == 0) return {};
        if (error.empty()) error = std::format("exit status {}", status);
        return std::unexpected(std::format("git {} failed: {}", *command.begin(), error));
    };

    const auto url = std::format("https://{}", name);
    std::string ref;
    std::string object_id;
    if ((revision.size() == 40 || revision.size() == 64) && std::ranges::all_of(revision, llvm::isHexDigit)) {
        ref = object_id = llvm::StringRef(revision).lower();
    } else {
        const bool explicit_ref = revision.starts_with("refs/tags/") || revision.starts_with("refs/heads/");
        const auto tag = explicit_ref ? std::string(revision) : std::format("refs/tags/{}", revision);
        const auto branch = explicit_ref ? std::string(revision) : std::format("refs/heads/{}", revision);
        const auto refs_path = (staging.path / "refs").string();
        auto listed = run_git({"ls-remote", "--refs", "--", url, tag, branch}, refs_path);
        if (!listed) return std::unexpected(listed.error());

        std::ifstream refs(refs_path);
        for (std::string oid, advertised; refs >> oid >> advertised;) {
            if (advertised == tag) {
                ref = std::move(advertised);
                object_id = std::move(oid);
                break;
            }
            if (advertised == branch) {
                ref = std::move(advertised);
                object_id = std::move(oid);
            }
        }
        if (ref.empty()) return std::unexpected(std::format("no Git tag or branch '{}' found at {}", revision, url));
        fs::remove(refs_path, ec);
        if (ec) return std::unexpected(std::format("cannot remove '{}': {}", refs_path, ec.message()));
    }
    const auto object_format = object_id.size() == 64 ? "--object-format=sha256" : "--object-format=sha1";
    if (auto init = run_git({"init", "--quiet", "--template=", object_format}); !init) {
        return std::unexpected(init.error());
    }
    if (auto fetch = run_git({"fetch", "--quiet", "--depth=1", "--no-tags", "--no-recurse-submodules", "--",
                              url, ref}); !fetch) {
        return std::unexpected(fetch.error());
    }
    if (auto checked_out = run_git({"checkout", "--quiet", "--detach", "--no-recurse-submodules", "FETCH_HEAD"});
        !checked_out) {
        return std::unexpected(checked_out.error());
    }
    auto manifest = read_dependency_manifest(repository, name);
    if (!manifest) return manifest;
    if (auto check = check_dependency_symlinks(repository); !check) return std::unexpected(check.error());

    // Publish the verified checkout in one rename, so readers never see a partial checkout.
    fs::rename(staging.path, checkout.parent_path(), ec);
    if (ec) {
        std::error_code inspect;
        if (fs::is_directory(checkout, inspect)) return read_dependency_manifest(checkout, name);
        return std::unexpected(std::format("cannot cache checkout '{}': {}", checkout.string(), ec.message()));
    }
    manifest->root = checkout;
    return manifest;
}

} // namespace

std::expected<void, std::string> create_project(std::string_view name) {
    if (!is_package_path(name) || name.contains('/')) {
        return std::unexpected(std::format("invalid project name '{}'; use a single package name", name));
    }
    if (name == "fmt") {
        return std::unexpected("project name 'fmt' conflicts with the starter's standard library import");
    }
    if (name == manifest_name || name == "main.baf") {
        return std::unexpected(std::format("project name '{}' conflicts with a starter file", name));
    }

    const fs::path root{name};
    std::error_code ec;
    if (!fs::create_directory(root, ec)) {
        if (!ec || ec == std::errc::file_exists) {
            return std::unexpected(std::format("'{}' already exists", root.string()));
        }
        return std::unexpected(std::format("cannot create directory '{}': {}", root.string(), ec.message()));
    }

    const auto manifest = root / manifest_name;
    if (auto result = write_project_file(manifest, std::format("name = \"{}\"\n", name)); !result) {
        fs::remove(root, ec);
        return result;
    }
    constexpr std::string_view starter =
        "import \"fmt\"\n\n"
        "fn main() void {\n"
        "\tfmt.println(\"Hello, world!\")\n"
        "}\n";
    if (auto result = write_project_file(root / "main.baf", starter); !result) {
        fs::remove(manifest, ec);
        fs::remove(root, ec);
        return result;
    }
    return {};
}

std::expected<void, std::string> check_baf_version(std::string_view required, std::string_view current) {
    const auto min_version = parse_semantic_version(required, false);
    if (!min_version) {
        return std::unexpected("must be a version such as \"0.2.5\"");
    }
    const auto compiler_version = parse_semantic_version(current, true);
    if (!compiler_version || *compiler_version == SemanticVersion{0, 0, 0}) {
        return {};
    }
    if (*compiler_version < *min_version) {
        return std::unexpected(std::format("requires baf {} or newer (this is baf {})", required, current));
    }
    return {};
}

Project::Project(ProjectManifest manifest, fs::path std_dir)
    : manifest_(std::move(manifest)), std_dir_(std::move(std_dir)) {}

std::expected<Project, std::string> Project::load() {
    std::error_code ec;
    const auto cwd = fs::current_path(ec);
    if (ec) return std::unexpected(std::format("cannot get working directory: {}", ec.message()));

    for (auto dir = cwd; ; dir = dir.parent_path()) {
        const auto manifest = dir / manifest_name;
        if (fs::is_regular_file(manifest, ec)) {
            auto config = read_manifest(dir);
            if (!config) return std::unexpected(config.error());
            const auto std_dir = fs::weakly_canonical(fs::absolute(resolve_std_dir(config->root)), ec);
            if (ec) return std::unexpected(std::format("cannot resolve standard library directory: {}", ec.message()));
            return Project{std::move(*config), std_dir};
        }
        if (ec && ec != std::errc::no_such_file_or_directory) {
            return std::unexpected(std::format("cannot inspect '{}': {}", manifest.string(), ec.message()));
        }
        if (dir == dir.root_path()) break;
    }
    return std::unexpected(std::format("baf.toml not found in '{}' or any parent directory", cwd.string()));
}

std::expected<const ProjectManifest*, std::string> Project::load_dependency(
    std::string_view name, std::string_view revision) {
    std::error_code ec;
    const auto cache = fs::weakly_canonical(manifest_.root / ".baf" / "deps", ec);
    if (ec) return std::unexpected(std::format("cannot resolve dependency cache directory: {}", ec.message()));

    llvm::SHA256 hash;
    hash.update(name);
    hash.update(llvm::StringRef("\0", 1));
    hash.update(revision);
    const auto checkout = cache / llvm::toHex(hash.final(), true) / last_component(name);
    if (const auto cached = dependency_manifests_.find(checkout); cached != dependency_manifests_.end()) {
        return &cached->second;
    }

    const bool exists = fs::is_directory(checkout, ec);
    if (ec && ec != std::errc::no_such_file_or_directory) {
        return std::unexpected(std::format("cannot inspect '{}': {}", checkout.string(), ec.message()));
    }
    auto manifest = exists ? read_dependency_manifest(checkout, name) : fetch_dependency(checkout, name, revision);
    if (!manifest) {
        return std::unexpected(std::format("dependency '{}' at revision '{}': {}", name, revision, manifest.error()));
    }
    return &dependency_manifests_.emplace(checkout, std::move(*manifest)).first->second;
}

std::expected<ResolvedPackage, std::string> Project::resolve_import(
    std::string_view import_path, const ProjectManifest* from) {
    if (!is_package_path(import_path)) {
        return std::unexpected(std::format("invalid import path '{}'; use a package path such as '{}/config'",
            import_path, from ? from->name : manifest_.name));
    }

    std::optional<fs::path> standard;
    if (!first_component(import_path).contains('.')) {
        standard = package_directory(std_dir_, import_path);
        if (standard && !has_baf_files(*standard)) standard.reset();
    }

    const ProjectManifest* owner = nullptr;
    if (from) {
        std::string_view prefix;
        if (matches_prefix(import_path, from->name)) {
            owner = from;
            prefix = from->name;
        }
        std::string_view revision;
        for (const auto& [name, dependency_revision] : from->dependencies) {
            if (name.size() > prefix.size() && matches_prefix(import_path, name)) {
                prefix = name;
                revision = dependency_revision;
            }
        }
        if (!revision.empty()) {
            auto loaded = load_dependency(prefix, revision);
            if (!loaded) return std::unexpected(loaded.error());
            owner = *loaded;
        }
    }

    if (owner) {
        auto suffix = import_path.substr(owner->name.size());
        if (!suffix.empty()) suffix.remove_prefix(1);
        if (auto local = package_directory(owner->root, suffix)) {
            if (auto check = owner->check_project_directory(*local); !check) {
                if (!standard) return std::unexpected(std::format("package '{}': {}", import_path, check.error()));
            } else if (!standard) {
                return ResolvedPackage{*local, owner};
            } else if (*standard != *local && has_baf_files(*local)) {
                return std::unexpected(std::format("ambiguous import '{}': found in '{}' and '{}'",
                    import_path, local->string(), standard->string()));
            }
        }
    }

    if (standard) return ResolvedPackage{*standard, nullptr};
    return std::unexpected(std::format("package '{}' not found", import_path));
}

std::expected<void, std::string> ProjectManifest::check_project_directory(const fs::path& dir) const {
    if (!under_root(dir.lexically_relative(root))) {
        return std::unexpected(std::format("directory '{}' is outside project '{}'", dir.string(), name));
    }
    std::error_code ec;
    for (auto parent = dir; parent != root; parent = parent.parent_path()) {
        if (fs::is_regular_file(parent / manifest_name, ec)) {
            return std::unexpected(std::format("directory is in a nested project at '{}'", parent.string()));
        }
    }
    return {};
}

std::string Project::standard_package_path(const fs::path& dir) const {
    const auto relative = dir.lexically_relative(std_dir_);
    return under_root(relative) && relative != "." ? relative.generic_string() : std::string{};
}

} // namespace baf_lang
