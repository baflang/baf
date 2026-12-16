#include "driver/loader.hpp"

#include "diag/diagnostic.hpp"
#include "driver/project.hpp"
#include "lexer/lexer.hpp"
#include "parser/parser.hpp"

#include <algorithm>
#include <filesystem>
#include <format>
#include <fstream>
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
    SourceOverlays overlays;
    std::vector<LoadedPackage> packages; // post-order (deps before dependents)
    std::unordered_map<std::string, size_t> key_to_id;
    std::unordered_set<std::string> visiting;

    std::expected<File, std::string> parse_baf_file(const std::string& path) {
        if (auto it = overlays.find(path); it != overlays.end()) {
            return parse_baf_source(it->second, path);
        }
        auto src = read_file_text(path);
        if (!src) return std::unexpected(src.error());
        return parse_baf_source(*src, path);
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
            fs::path p = entry.path();
            if (p.extension() != ".baf") continue;
            if (!include_tests && is_test_filename(p)) continue;
            file_paths.push_back(fs::weakly_canonical(p));
        }
        if (ec) {
            visiting.erase(canon);
            return std::unexpected(std::format("cannot read directory '{}': {}", canon, ec.message()));
        }
        for (const auto& [file, source] : overlays) {
            fs::path p(file);
            if (p.parent_path() == canon && p.extension() == ".baf" &&
                (include_tests || !is_test_filename(p))) {
                file_paths.push_back(std::move(p));
            }
        }
        std::sort(file_paths.begin(), file_paths.end());
        file_paths.erase(std::unique(file_paths.begin(), file_paths.end()), file_paths.end());
        if (file_paths.empty()) {
            visiting.erase(canon);
            return std::unexpected(std::format("no .baf files found in '{}'", canon));
        }

        LoadedPackage pkg;
        pkg.dir = canon;

        if (!editor_file.empty()) {
            auto parsed = parse_baf_file(editor_file.string());
            if (!parsed) {
                visiting.erase(canon);
                return std::unexpected(parsed.error());
            }
            pkg.files.push_back(LoadedFile{editor_file.string(), std::move(*parsed), is_test_filename(editor_file)});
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
            pkg.files.push_back(LoadedFile{fp.string(), std::move(*parsed), is_test_filename(fp)});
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
        pkg.files.push_back(LoadedFile{abs.string(), std::move(*parsed), is_test_filename(abs)});

        // When testing or benchmarking a single file, also load the ordinary source files.
        if (include_tests) {
            std::vector<fs::path> siblings;
            std::error_code ec;
            for (const auto& entry : fs::directory_iterator(dir_str, ec)) {
                if (!entry.is_regular_file()) continue;
                fs::path p = fs::weakly_canonical(entry.path());
                if (p.extension() != ".baf" || p == abs || is_test_filename(p)) continue;
                siblings.push_back(p);
            }
            std::sort(siblings.begin(), siblings.end());
            for (const auto& sp : siblings) {
                auto sib_parsed = parse_baf_file(sp.string());
                if (!sib_parsed) {
                    return std::unexpected(sib_parsed.error());
                }
                pkg.files.push_back(LoadedFile{sp.string(), std::move(*sib_parsed), false});
            }
        }

        return finish_package(std::move(pkg), manifest);
    }
};

} // namespace

std::expected<Program, std::string> ProgramLoader::load_entry(
    const std::string& entry_path, EntryMode entry_mode, const SourceOverlays* overlays) {
    auto project = Project::load();
    if (!project) return std::unexpected(project.error());
    LoaderState state(*project);
    fs::path p = fs::weakly_canonical(fs::absolute(entry_path));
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

    Program prog;
    prog.packages = std::move(state.packages);
    prog.root_pkg_id = *root_id;
    prog.entry_mode = entry_mode;
    return prog;
}

} // namespace baf_lang
