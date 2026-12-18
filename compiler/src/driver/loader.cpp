#include "driver/loader.hpp"

#include "diag/diagnostic.hpp"
#include "driver/project.hpp"
#include "lexer/lexer.hpp"
#include "parser/parser.hpp"

#include <llvm/TargetParser/Host.h>
#include <llvm/TargetParser/Triple.h>
#include <llvm/Support/SHA256.h>

#include <algorithm>
#include <filesystem>
#include <format>
#include <fstream>
#include <set>
#include <sstream>
#include <string_view>
#include <unordered_set>

namespace fs = std::filesystem;

namespace baf_lang {

namespace {

std::expected<std::string, std::string> read_file_text(const std::string& path) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) {
        return std::unexpected(std::format("cannot open file '{}'", path));
    }
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

bool is_test_filename(const fs::path& p) {
    constexpr std::string_view suffix = ".test.baf";
    const auto name = p.filename().string();
    return name.size() > suffix.size() && name.ends_with(suffix);
}

bool matches_target(const fs::path& path, const llvm::Triple& target) {
    const auto filename = path.stem().string();
    std::string_view stem(filename);
    if (stem.ends_with(".test")) stem.remove_suffix(5);
    const auto dot = stem.rfind('.');
    if (dot == std::string_view::npos || dot == 0) return true;

    const auto suffix = stem.substr(dot + 1);
    const auto separator = suffix.find('_');
    const auto os = suffix.substr(0, separator);
    const auto arch = separator == std::string_view::npos
        ? std::string_view{} : suffix.substr(separator + 1);
    if (os != "linux" && os != "darwin" && os != "windows") return true;
    if (separator != std::string_view::npos && arch != "x86_64" && arch != "aarch64") return true;

    const bool os_matches = (os == "linux" && target.isOSLinux()) ||
                            (os == "darwin" && target.isMacOSX()) ||
                            (os == "windows" && target.isOSWindows());
    return os_matches && (arch.empty() ||
                          (arch == "x86_64" && target.getArch() == llvm::Triple::x86_64) ||
                          (arch == "aarch64" && target.getArch() == llvm::Triple::aarch64));
}

bool has_main(const File& file) {
    return std::ranges::any_of(file.decls, [](const Decl& decl) {
        const auto* fn = std::get_if<FuncDecl>(&decl.node);
        return fn && fn->name == "main" && !fn->receiver;
    });
}

std::expected<File, std::string> parse_baf_source(std::string_view source, const std::string& path) {
    DiagnosticEngine diag;
    Lexer lexer(source, diag);
    auto tokens = lexer.tokenize();
    if (diag.has_errors()) {
        return std::unexpected(diag.format_all(path));
    }
    Parser parser(tokens, diag);
    auto parsed = parser.parse_file();
    if (!parsed) {
        return std::unexpected(diag.format_all(path));
    }
    return parsed;
}

struct LoaderState {
    explicit LoaderState(Project& project) : project(project) {}

    Project& project;
    const llvm::Triple target{llvm::sys::getDefaultTargetTriple()};
    SourceOverlays overlays;
    std::vector<LoadedPackage> packages; // post-order (deps before dependents)
    std::unordered_map<std::string, size_t> key_to_id;
    std::unordered_set<std::string> visiting;

    std::expected<LoadedFile, std::string> parse_baf_file(const std::string& path) {
        auto parse = [&](std::string_view source) -> std::expected<LoadedFile, std::string> {
            auto ast = parse_baf_source(source, path);
            if (!ast) return std::unexpected(ast.error());
            llvm::SHA256 hash;
            hash.update(source);
            return LoadedFile{path, std::move(*ast), is_test_filename(path), hash.final()};
        };
        if (auto it = overlays.find(path); it != overlays.end()) {
            return parse(it->second);
        }
        auto src = read_file_text(path);
        if (!src) return std::unexpected(src.error());
        return parse(*src);
    }

    std::expected<size_t, std::string> finish_package(LoadedPackage pkg, const ProjectManifest* manifest) {
        pkg.name = fs::path(pkg.dir).filename().string();
        pkg.std_package_path = project.standard_package_path(pkg.dir);

        for (const auto& file : pkg.files) {
            for (const auto& imp : file.ast.imports) {
                const auto& loc = imp.span.start;
                auto dependency = project.resolve_import(imp.path, manifest);
                if (!dependency) {
                    return std::unexpected(std::format("{}:{}:{}: error: {}", file.path, loc.line, loc.col,
                                                       dependency.error()));
                }
                auto dep_id = load_package_dir(dependency->dir.string(), imp.path, false, dependency->manifest);
                if (!dep_id) return std::unexpected(dep_id.error());

                const auto& alias = imp.alias ? *imp.alias : packages[*dep_id].name;
                if (!imp.alias && !Lexer::is_identifier(alias)) {
                    return std::unexpected(std::format(
                        "{}:{}:{}: error: import '{}' needs an explicit alias because '{}' is not an identifier",
                        file.path, loc.line, loc.col, imp.path, alias));
                }
                if (!pkg.file_imports[&file.ast].emplace(alias, *dep_id).second) {
                    return std::unexpected(std::format("{}:{}:{}: error: duplicate import alias '{}'",
                                                       file.path, loc.line, loc.col, alias));
                }
            }
        }

        pkg.id = packages.size();
        packages.push_back(std::move(pkg));
        return packages.back().id;
    }

    std::expected<size_t, std::string> load_package_dir(
        const std::string& dir_str, const std::string& import_label, bool include_tests, const ProjectManifest* manifest,
        const fs::path& editor_file = {}) {
        std::string canon = fs::weakly_canonical(fs::path(dir_str)).string();
        std::string cache_key = include_tests ? ("test:" + canon) : canon;
        if (auto it = key_to_id.find(cache_key); it != key_to_id.end()) {
            return it->second;
        }
        if (visiting.contains(canon)) {
            return std::unexpected(std::format("error: circular import involving '{}'", import_label));
        }
        visiting.insert(canon);

        std::vector<fs::path> file_paths;
        std::error_code ec;
        for (const auto& entry : fs::directory_iterator(canon, ec)) {
            if (!entry.is_regular_file()) continue;
            const fs::path& p = entry.path();
            if (p.extension() != ".baf") continue;
            if (!include_tests && is_test_filename(p)) continue;
            if (matches_target(p, target)) file_paths.push_back(fs::weakly_canonical(p));
        }
        if (ec) {
            visiting.erase(canon);
            return std::unexpected(std::format("cannot read directory '{}': {}", canon, ec.message()));
        }
        for (const auto& [file, source] : overlays) {
            fs::path p(file);
            if (p.parent_path() == canon && p.extension() == ".baf" &&
                (include_tests || !is_test_filename(p)) && matches_target(p, target)) {
                file_paths.push_back(std::move(p));
            }
        }
        std::sort(file_paths.begin(), file_paths.end());
        file_paths.erase(std::unique(file_paths.begin(), file_paths.end()), file_paths.end());
        if (file_paths.empty()) {
            visiting.erase(canon);
            return std::unexpected(std::format("no .baf files found in '{}' for target '{}'", canon, target.str()));
        }

        LoadedPackage pkg;
        pkg.dir = canon;

        if (!editor_file.empty()) {
            auto parsed = parse_baf_file(editor_file.string());
            if (!parsed) {
                visiting.erase(canon);
                return std::unexpected(parsed.error());
            }
            pkg.files.push_back(std::move(*parsed));
        }

        std::optional<std::string> sibling_error;
        for (const auto& fp : file_paths) {
            if (fp == editor_file) continue;
            auto parsed = parse_baf_file(fp.string());
            if (!parsed) {
                if (!editor_file.empty()) {
                    if (!sibling_error) sibling_error = std::move(parsed.error());
                    continue;
                }
                visiting.erase(canon);
                return std::unexpected(parsed.error());
            }
            pkg.files.push_back(std::move(*parsed));
        }
        // An editor can check one of several standalone programs in the same directory.
        bool standalone = !editor_file.empty() &&
                          std::ranges::count_if(pkg.files, [](const auto& file) { return has_main(file.ast); }) > 1;
        if (standalone) {
            pkg.files.resize(1);
        } else if (sibling_error) {
            visiting.erase(canon);
            return std::unexpected(std::move(*sibling_error));
        }
        // Preserve the declaration order of ordinary directory checks.
        std::ranges::sort(pkg.files, {}, &LoadedFile::path);

        auto id = finish_package(std::move(pkg), manifest);
        visiting.erase(canon);
        if (id) key_to_id.emplace(cache_key, *id);
        return id;
    }

    std::expected<size_t, std::string> load_single_file(
        const std::string& file_path, bool include_tests, const ProjectManifest* manifest) {
        fs::path abs = fs::weakly_canonical(fs::path(file_path));
        std::string dir_str = abs.parent_path().string();

        auto parsed = parse_baf_file(abs.string());
        if (!parsed) {
            return std::unexpected(parsed.error());
        }

        LoadedPackage pkg;
        pkg.dir = dir_str;
        pkg.files.push_back(std::move(*parsed));

        // When testing or benchmarking a single file, also load the ordinary source files.
        if (include_tests) {
            std::vector<fs::path> siblings;
            std::error_code ec;
            for (const auto& entry : fs::directory_iterator(dir_str, ec)) {
                if (!entry.is_regular_file()) continue;
                const auto& path = entry.path();
                if (path.extension() != ".baf" || is_test_filename(path) || !matches_target(path, target)) continue;
                fs::path p = fs::weakly_canonical(path);
                if (p != abs) siblings.push_back(std::move(p));
            }
            std::sort(siblings.begin(), siblings.end());
            for (const auto& sp : siblings) {
                auto sib_parsed = parse_baf_file(sp.string());
                if (!sib_parsed) {
                    return std::unexpected(sib_parsed.error());
                }
                // The original directory entry is an ordinary source file, even if its
                // canonical path is a symlink to a filename with the test suffix.
                sib_parsed->is_test_file = false;
                pkg.files.push_back(std::move(*sib_parsed));
            }
        }

        return finish_package(std::move(pkg), manifest);
    }
};

} // namespace

std::expected<std::vector<std::string>, std::string> ProgramLoader::discover_test_packages(
    const std::string& directory) {
    auto project = Project::load();
    if (!project) return std::unexpected(project.error());

    std::error_code ec;
    const auto root = fs::canonical(directory, ec);
    if (ec) return std::unexpected(std::format("cannot resolve directory '{}': {}", directory, ec.message()));
    if (project->standard_package_path(root).empty()) {
        if (auto check = project->manifest().check_project_directory(root); !check) {
            return std::unexpected(check.error());
        }
    }

    const llvm::Triple target{llvm::sys::getDefaultTargetTriple()};
    std::set<std::string> packages;
    const fs::recursive_directory_iterator end;
    for (fs::recursive_directory_iterator entry(directory, ec); !ec && entry != end; entry.increment(ec)) {
        const auto& path = entry->path();
        if (fs::is_directory(entry->symlink_status(ec))) {
            if (path.filename().string().starts_with('.') || fs::is_regular_file(path / "baf.toml", ec)) {
                entry.disable_recursion_pending();
            }
        } else if (!ec && is_test_filename(path) && matches_target(path, target) && entry->is_regular_file(ec)) {
            packages.insert(path.parent_path().string());
        }
        if (ec == std::errc::no_such_file_or_directory) ec.clear();
        if (ec) return std::unexpected(std::format("cannot inspect '{}': {}", path.string(), ec.message()));
    }
    if (ec) return std::unexpected(std::format("cannot read directory '{}': {}", directory, ec.message()));
    return std::vector(packages.begin(), packages.end());
}

std::expected<Program, std::string> ProgramLoader::load_entry(
    const std::string& entry_path, EntryMode entry_mode, const SourceOverlays* overlays, bool include_runtime) {
    auto project = Project::load();
    if (!project) return std::unexpected(project.error());
    LoaderState state(*project);
    const fs::path requested_path = fs::absolute(entry_path);
    fs::path p = fs::weakly_canonical(requested_path);
    if (overlays) {
        for (const auto& [file, source] : *overlays) {
            state.overlays.emplace(fs::weakly_canonical(fs::absolute(file)).string(), source);
        }
    }
    const auto* manifest = &project->manifest();
    if (!state.overlays.contains(p.string()) && !fs::exists(p)) {
        auto resolved = project->resolve_import(entry_path, manifest);
        if (!resolved) return std::unexpected(std::format("path '{}' does not exist: {}", entry_path, resolved.error()));
        p = std::move(resolved->dir);
        manifest = resolved->manifest;
    } else if (!project->standard_package_path(p).empty()) {
        manifest = nullptr;
    } else if (fs::is_directory(p)) {
        if (auto check = manifest->check_project_directory(p); !check) return std::unexpected(check.error());
    }
    if (requested_path.extension() == ".baf" && !fs::is_directory(p) && !matches_target(requested_path, state.target)) {
        return std::unexpected(std::format("'{}' does not match target '{}'", entry_path, state.target.str()));
    }

    std::expected<size_t, std::string> root_id;
    const bool include_tests = entry_mode != EntryMode::Main;
    if (fs::is_directory(p)) {
        root_id = state.load_package_dir(p.string(), entry_path, include_tests, manifest);
    } else if (overlays) {
        const bool is_test_file = is_test_filename(p);
        if (is_test_file && entry_mode == EntryMode::Main) entry_mode = EntryMode::Test;
        root_id = state.load_package_dir(p.parent_path().string(), entry_path, is_test_file || include_tests, manifest, p);
    } else {
        root_id = state.load_single_file(p.string(), include_tests, manifest);
    }
    if (!root_id) {
        return std::unexpected(root_id.error());
    }

    // Compiler-generated code and the C++ runtime call functions defined in this
    // package. Ordinary editor typechecks only need the program's imports,
    // but heap escape analysis also needs the runtime's code.
    if (!overlays || include_runtime) {
        auto runtime = project->resolve_import("runtime", nullptr);
        if (!runtime) return std::unexpected(std::format("standard library: {}", runtime.error()));
        if (fs::path(state.packages[*root_id].dir) != fs::weakly_canonical(runtime->dir)) {
            auto id = state.load_package_dir(runtime->dir.string(), "runtime", false, nullptr);
            if (!id) return std::unexpected(id.error());
        }
    }

    Program prog;
    prog.packages = std::move(state.packages);
    prog.root_pkg_id = *root_id;
    prog.entry_mode = entry_mode;
    return prog;
}

} // namespace baf_lang
