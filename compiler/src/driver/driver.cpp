#include "driver/driver.hpp"

#include "codegen/embedded_runtime.hpp"
#include "diag/diagnostic.hpp"
#include "driver/build_cache.hpp"
#include "driver/loader.hpp"
#include "lexer/lexer.hpp"
#include "parser/parser.hpp"
#include "sema/typechecker.hpp"

#include <lld/Common/CommonLinkerContext.h>
#include <lld/Common/Driver.h>
#include <llvm/Support/JSON.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/raw_ostream.h>

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <functional>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <sys/mman.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

LLD_HAS_DRIVER(elf)

namespace baf_lang {

namespace {

std::expected<int, std::string> run_process(const std::vector<std::string>& args, int results_fd) {
    std::vector<char*> c_args;
    c_args.reserve(args.size() + 1);
    for (const auto& a : args) {
        c_args.push_back(const_cast<char*>(a.c_str()));
    }
    c_args.push_back(nullptr);

    pid_t pid = ::fork();
    if (pid < 0) {
        return std::unexpected("fork() failed");
    }
    if (pid == 0) {
        if (results_fd >= 0 && ::fcntl(results_fd, F_SETFD, 0) < 0) {
            ::_exit(127);
        }
        ::execvp(c_args[0], c_args.data());
        ::_exit(127);
    }
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) return std::unexpected("waitpid() failed");
    }
    if (WIFEXITED(status)) {
        return WEXITSTATUS(status);
    }
    if (WIFSIGNALED(status)) {
        return 128 + WTERMSIG(status);
    }
    return 1;
}

std::string make_temp_path(std::string_view prefix, std::string_view ext) {
    std::filesystem::path dir = std::filesystem::temp_directory_path();
    std::string tmpl = (dir / std::format("{}_XXXXXX", prefix)).string();
    std::vector<char> buf(tmpl.begin(), tmpl.end());
    buf.push_back('\0');
    int fd = ::mkstemp(buf.data());
    if (fd >= 0) {
        ::close(fd);
        std::filesystem::remove(buf.data());
    }
    return std::string(buf.data()) + std::string(ext);
}

struct TempFileGuard {
    std::string path;
    ~TempFileGuard() {
        if (!path.empty()) {
            std::error_code ec;
            std::filesystem::remove(path, ec);
        }
    }
};

struct TempDirGuard {
    std::filesystem::path path;
    ~TempDirGuard() {
        if (!path.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(path, ec);
        }
    }
};

struct TestResultsFile {
    int fd;
    ~TestResultsFile() { ::close(fd); }
};

void print_diagnostic(const std::string& message) {
    std::cerr << message;
    if (!message.ends_with('\n')) std::cerr << '\n';
}

std::string editor_type_name(const Type* type, const SemaResult& sema, size_t pkg_id,
                             const std::unordered_map<std::string, size_t>& imports) {
    if (!type) return "<unknown>";
    auto name = [&](const Type* part) { return editor_type_name(part, sema, pkg_id, imports); };
    auto list = [&](const std::vector<const Type*>& parts) {
        std::string result;
        for (const Type* part : parts) {
            if (!result.empty()) result += ", ";
            result += name(part);
        }
        return result;
    };
    auto qualified = [&](const auto& named) {
        std::string result;
        if (named.owner_pkg_id != pkg_id && named.owner_pkg_id < sema.packages.size()) {
            std::string_view alias;
            for (const auto& [import_name, import_id] : imports) {
                if (import_id == named.owner_pkg_id && (alias.empty() || import_name < alias)) alias = import_name;
            }
            result = std::string(alias.empty() ? sema.packages[named.owner_pkg_id].name : alias) + ".";
        }
        if (named.generic_type_args.empty()) return result + named.name;
        return result + named.generic_template_name + "<" + list(named.generic_type_args) + ">";
    };
    if (type->is_enum()) return qualified(*type->enum_info);
    switch (type->kind) {
    case TypeKind::Pointer: return "*" + name(type->elem);
    case TypeKind::Slice: return "[]" + name(type->elem);
    case TypeKind::Array: return "[" + std::to_string(type->array_len) + "]" + name(type->elem);
    case TypeKind::Map: return "map[" + name(type->key) + "]" + name(type->val);
    case TypeKind::Struct: return qualified(*type->struct_info);
    case TypeKind::Interface: return qualified(*type->interface_info);
    case TypeKind::Func: {
        std::string signature = "fn(";
        for (size_t i = 0; i < type->func_params.size(); ++i) {
            if (i != 0) signature += ", ";
            const Type* param = type->func_params[i];
            if (type->func_variadic && i + 1 == type->func_params.size() && param && param->is_slice()) {
                signature += "..." + name(param->elem);
            } else {
                signature += name(param);
            }
        }
        return signature + ") " + name(type->func_return);
    }
    case TypeKind::Tuple: return "(" + list(type->tuple_elems) + ")";
    default: return type->name;
    }
}

std::string editor_hover_info(const SemaResult& sema, const LoadedPackage& pkg, std::string_view file) {
    const std::unordered_map<std::string, size_t> empty_imports;
    const auto* imports = &empty_imports;
    for (const auto& loaded : pkg.files) {
        if (loaded.path == file) {
            if (auto it = pkg.file_imports.find(&loaded.ast); it != pkg.file_imports.end()) imports = &it->second;
            break;
        }
    }
    // Generic instantiations can give the same token multiple concrete types.
    std::map<std::pair<uint32_t, uint32_t>, std::set<std::string>> hovers;
    for (const auto& hover : sema.editor_hovers) {
        std::string signature = editor_type_name(hover.type, sema, pkg.id, *imports);
        if (!hover.name.empty()) signature = hover.name + " " + signature;
        hovers[{hover.span.start.offset, hover.span.end.offset}].insert(std::move(signature));
    }
    llvm::json::Array items;
    for (const auto& [range, signatures] : hovers) {
        llvm::json::Array types;
        for (const auto& signature : signatures) types.push_back(signature);
        items.push_back(llvm::json::Object{
            {"start", range.first}, {"end", range.second}, {"signatures", std::move(types)},
        });
    }
    std::string output;
    llvm::raw_string_ostream stream(output);
    stream << llvm::json::Value(std::move(items)) << '\n';
    return output;
}

} // namespace

std::expected<std::string, std::string> compile_source_to_ir(
    std::string_view source, std::string_view filename, BuildProfile profile,
    std::string_view std_package_path) {
    DiagnosticEngine diag;
    Lexer lexer(source, diag);
    auto tokens = lexer.tokenize();
    if (diag.has_errors()) {
        return std::unexpected(diag.format_all(filename));
    }

    Parser parser(tokens, diag);
    auto file = parser.parse_file();
    if (!file) {
        return std::unexpected(diag.format_all(filename));
    }

    TypeChecker tc(diag);
    auto sema = tc.check(*file, std_package_path);
    if (!sema) {
        return std::unexpected(diag.format_all(filename));
    }

    LLVMCodegen codegen(diag, profile);
    auto ir = codegen.emit_ir(*file, *sema, filename);
    if (!ir) {
        return std::unexpected(diag.format_all(filename));
    }
    return *ir;
}

namespace {

bool stderr_wants_color() noexcept {
    if (::isatty(STDERR_FILENO) == 0) return false;
    const char* no_color = std::getenv("NO_COLOR");
    if (no_color != nullptr && no_color[0] != '\0') return false;
    const char* term = std::getenv("TERM");
    return term == nullptr || std::string_view(term) != "dumb";
}

std::expected<void, std::string> compile_program(const Program& prog, const CompileOptions& opts,
                                                const std::string& object, std::string_view runtime_bitcode,
                                                std::vector<std::string>& libraries) {
    DiagnosticEngine diag;
    TypeChecker tc(diag);
    auto sema = tc.check_program(prog);
    if (!sema) {
        return std::unexpected(diag.format_all(opts.input_path));
    }
    auto emit_warnings = [&]() {
        if (diag.has_warnings()) {
            std::cerr << diag.format_warnings(opts.input_path, stderr_wants_color());
        }
    };

    if (opts.check_only) {
        if (opts.report_escapes) {
            LLVMCodegen codegen(diag, opts.profile, false, opts.target_cpu);
            if (!codegen.report_escapes(prog, *sema, opts.input_path)) {
                return std::unexpected(diag.format_all(opts.input_path));
            }
        }
        emit_warnings();
        return {};
    }

    LLVMCodegen codegen(diag, opts.profile, opts.report_escapes, opts.target_cpu);
    if (opts.emit_ir) {
        auto ir = codegen.emit_ir(prog, *sema, opts.input_path);
        if (!ir) {
            return std::unexpected(diag.format_all(opts.input_path));
        }
        emit_warnings();
        if (opts.output_path.empty()) {
            std::cout << *ir;
        } else {
            std::ofstream ofs(opts.output_path);
            if (!ofs) {
                return std::unexpected(std::format("cannot write IR to '{}'", opts.output_path));
            }
            ofs << *ir;
        }
        return {};
    }

    if (opts.entry_mode == EntryMode::Main && sema->entry_main == nullptr) {
        return std::unexpected(std::format(
            "{}:1:1: error: executable requires an entry point 'fn main()' or 'fn main() error'",
            opts.input_path));
    }

    auto obj_res = codegen.emit_object(prog, *sema, opts.input_path, object, runtime_bitcode, opts.test_results_fd);
    if (!obj_res) {
        return std::unexpected(diag.format_all(opts.input_path));
    }
    libraries = sema->libraries;
    emit_warnings();
    return {};
}

} // namespace

namespace {

// The linker inputs around the program's own objects.
struct LibraryInputs {
    std::vector<std::string> before;
    std::vector<std::string> after;
};

// A program that calls libraries starts through the C library's startup files.
std::expected<LibraryInputs, std::string> library_inputs(const LinkSettings& link, const std::vector<std::string>& libraries) {
    std::vector<std::string> search = link.search;
    const std::string arch =
#if defined(__aarch64__)
        "aarch64";
    constexpr std::string_view loaders[] = {"/lib/ld-linux-aarch64.so.1", "/lib/ld-musl-aarch64.so.1"};
#else
        "x86_64";
    constexpr std::string_view loaders[] = {"/lib64/ld-linux-x86-64.so.2", "/lib/ld-musl-x86_64.so.1"};
#endif
    for (const auto& dir : {"/usr/lib/" + arch + "-linux-gnu", "/lib/" + arch + "-linux-gnu", std::string("/usr/lib64"),
                            std::string("/usr/local/lib"), std::string("/usr/lib"), std::string("/lib")}) {
        search.push_back(dir);
    }
    const auto find = [&](std::string_view name) -> std::expected<std::string, std::string> {
        for (const auto& dir : search) {
            const auto path = std::filesystem::path(dir) / name;
            if (std::error_code ec; std::filesystem::exists(path, ec)) return path.string();
        }
        return std::unexpected(std::format("cannot find '{}', which the C library provides; programs that call libraries "
                                           "need the C library's development files", name));
    };
    LibraryInputs out;
    if (link.is_static) {
        out.before.push_back("-static");
    } else {
        const auto* loader = std::ranges::find_if(loaders, [](std::string_view path) {
            std::error_code ec;
            return std::filesystem::exists(path, ec);
        });
        if (loader == std::end(loaders)) return std::unexpected("cannot find the dynamic loader of the C library");
        out.before.push_back("--dynamic-linker=" + std::string(*loader));
    }
    for (const auto* name : {"crt1.o", "crti.o"}) {
        auto file = find(name);
        if (!file) return std::unexpected(file.error());
        out.before.push_back(*file);
    }
    for (const auto& dir : search) out.after.push_back("-L" + dir);
    out.after.push_back("--start-group");
    for (const auto& library : libraries) {
        const auto it = link.libraries.find(library);
        for (const auto& input : it != link.libraries.end() ? it->second : std::vector<std::string>{library}) {
            out.after.push_back(input.contains('/') ? input : "-l" + input);
        }
    }
    out.after.push_back("-lc");
    out.after.push_back("--end-group");
    auto end = find("crtn.o");
    if (!end) return std::unexpected(end.error());
    out.after.push_back(*end);
    return out;
}

// The compiled std/runtime that programs link.
struct RuntimeFiles {
    std::filesystem::path directory;
    TempDirGuard temporary; // Holds the files if there is no cache.

    std::string object() const { return (directory / "runtime.o").string(); }
    std::string bitcode() const { return (directory / "runtime.bc").string(); }
};

std::expected<void, std::string> compile_runtime(const std::filesystem::path& source, const std::filesystem::path& out) {
    auto prog = ProgramLoader::load_entry(source.string(), EntryMode::Main);
    if (!prog) return std::unexpected(prog.error());
    DiagnosticEngine diag;
    TypeChecker tc(diag);
    auto sema = tc.check_program(*prog);
    if (!sema) return std::unexpected(diag.format_all(source.string()));
    sema->uses_spawn = true;
    LLVMCodegen codegen(diag, BuildProfile::Optimized);
    if (!codegen.emit_runtime(*prog, *sema, (out / "runtime.o").string(), (out / "runtime.bc").string())) {
        return std::unexpected(diag.format_all(source.string()));
    }
    return {};
}

// Finds the compiled runtime for prog, or compiles it.
std::expected<void, std::string> prepare_runtime(const Program& prog, RuntimeFiles& files) {
    files.directory = runtime_cache_entry(prog);
    std::error_code ec;
    if (!files.directory.empty() && std::filesystem::exists(files.directory, ec)) return {};
    const auto runtime = std::ranges::find(prog.packages, "runtime", &LoadedPackage::std_package_path);
    std::expected<void, std::string> compiled;
    if (!files.directory.empty()) {
        store_runtime(files.directory, [&](const std::filesystem::path& out) {
            compiled = compile_runtime(runtime->dir, out);
            return compiled.has_value();
        });
        if (!compiled || std::filesystem::exists(files.directory, ec)) return compiled;
    }
    // The cache is off or cannot be written.
    auto name = (std::filesystem::temp_directory_path() / "baf_runtime-XXXXXX").string();
    if (::mkdtemp(name.data()) == nullptr) return std::unexpected("cannot create a temporary directory");
    files.directory = files.temporary.path = name;
    return compile_runtime(runtime->dir, files.directory);
}

// strip leaves debug info out of the linked binary.
std::expected<void, std::string> compile_loaded(const Program& prog, const CompileOptions& opts, bool strip) {
    if (opts.check_only || opts.emit_ir) {
        std::vector<std::string> ignored;
        return compile_program(prog, opts, {}, {}, ignored);
    }

    TempFileGuard obj_guard{make_temp_path("baf_obj", ".o")};
    RuntimeFiles runtime;
    std::unique_ptr<llvm::MemoryBuffer> runtime_bitcode;
    if (prog.has_prebuilt_runtime()) {
        if (auto prepared = prepare_runtime(prog, runtime); !prepared) return prepared;
    }
    const auto cache_entry = build_cache_entry(prog, opts);
    std::vector<std::string> libraries;
    const bool cached = restore_cached_objects(cache_entry, obj_guard.path, libraries);
    if (!cached) {
        if (prog.has_prebuilt_runtime() && opts.profile == BuildProfile::Optimized) {
            auto buffer = llvm::MemoryBuffer::getFile(runtime.bitcode(), false, false);
            if (!buffer) return std::unexpected(std::format("cannot read '{}'", runtime.bitcode()));
            runtime_bitcode = std::move(*buffer);
        }
        auto compiled = compile_program(prog, opts, obj_guard.path,
                                        runtime_bitcode ? std::string_view(runtime_bitcode->getBuffer())
                                                        : std::string_view(), libraries);
        if (!compiled) return compiled;
    }

    const std::string out_bin = opts.output_path.empty() ? prog.output_name : opts.output_path;

    TempFileGuard rt_archive_guard{make_temp_path("baf_rt", ".a")};
    {
        std::ofstream rt_ofs(rt_archive_guard.path, std::ios::binary);
        if (!rt_ofs) {
            return std::unexpected(
                std::format("cannot write runtime archive '{}'", rt_archive_guard.path));
        }
        rt_ofs.write(reinterpret_cast<const char*>(kEmbeddedRuntimeArchive),
                     static_cast<std::streamsize>(kEmbeddedRuntimeArchiveSize));
        if (!rt_ofs) {
            return std::unexpected(
                std::format("failed writing runtime archive '{}'", rt_archive_guard.path));
        }
    }

    LibraryInputs inputs;
    if (!libraries.empty()) {
        auto found = library_inputs(prog.link, libraries);
        if (!found) return std::unexpected(found.error());
        inputs = std::move(*found);
    }
    std::vector<const char*> link_args = {"ld.lld", "--gc-sections", "-e", "_start", "-o", out_bin.c_str()};
    if (libraries.empty()) link_args.push_back("-static");
    for (const auto& input : inputs.before) link_args.push_back(input.c_str());
    link_args.push_back(obj_guard.path.c_str());
    const std::string runtime_object = runtime.object();
    if (prog.has_prebuilt_runtime()) {
        link_args.push_back(runtime_object.c_str());
    }
    // Before the libraries, whose libgcc also has a __morestack.
    link_args.push_back(rt_archive_guard.path.c_str());
    for (const auto& input : inputs.after) link_args.push_back(input.c_str());
    if (strip) {
        link_args.push_back("--strip-debug");
    }
    std::string lld_stdout;
    std::string lld_stderr;
    llvm::raw_string_ostream out_os(lld_stdout);
    llvm::raw_string_ostream err_os(lld_stderr);
    bool linked = lld::elf::link(link_args, out_os, err_os, false, false);
    out_os.flush();
    err_os.flush();
    if (lld::hasContext()) {
        lld::CommonLinkerContext::destroy();
    }
    if (!linked) {
        std::string msg = !lld_stderr.empty() ? lld_stderr : lld_stdout;
        if (msg.empty()) {
            msg = "lld::elf::link failed";
        }
        return std::unexpected(std::format("linker failed: {}", msg));
    }

    if (!cached) store_cached_objects(cache_entry, obj_guard.path, libraries);
    return {};
}

} // namespace

std::expected<void, std::string> compile_file(const CompileOptions& opts) {
    auto prog = ProgramLoader::load_entry(opts.input_path, opts.entry_mode);
    if (!prog) return std::unexpected(prog.error());
    return compile_loaded(*prog, opts, opts.strip.value_or(prog->build.strip));
}

std::expected<std::string, std::string> check_editor_file(
    const CompileOptions& opts, std::string_view overlay_json, bool hover_info) {
    const auto& path = opts.input_path;
    auto json = llvm::json::parse(overlay_json);
    if (!json) return std::unexpected(llvm::toString(json.takeError()));
    const auto* object = json->getAsObject();
    if (!object) return std::unexpected("expected a JSON object mapping .baf paths to source text");

    SourceOverlays overlays;
    for (const auto& [key, value] : *object) {
        auto source = value.getAsString();
        if (!source || key.str().empty()) {
            return std::unexpected("expected a nonempty file path and a source string");
        }
        overlays.emplace(key.str(), *source);
    }

    auto prog = ProgramLoader::load_entry(path, EntryMode::Main, &overlays, opts.report_escapes && !hover_info);
    if (!prog) return std::unexpected(prog.error());

    DiagnosticEngine diag;
    if (hover_info) {
        const auto file = std::filesystem::weakly_canonical(std::filesystem::absolute(path)).string();
        TypeChecker tc(diag, file);
        return editor_hover_info(tc.analyze_program(*prog), prog->packages[prog->root_pkg_id], file);
    }
    TypeChecker tc(diag);
    auto sema = tc.check_program(*prog);
    if (!sema) return std::unexpected(diag.format_all(path));
    if (opts.report_escapes) {
        LLVMCodegen codegen(diag, opts.profile, false, opts.target_cpu);
        if (!codegen.report_escapes(*prog, *sema, path)) {
            return std::unexpected(diag.format_all(path));
        }
    }
    return diag.format_all(path);
}

namespace {

// Mirrors the typechecker's rule for benchmark functions: free, non-extern
// functions named bench_* in the root package's test or bench files.
bool has_benchmarks(const Program& prog) {
    for (const auto& pkg : prog.packages) {
        if (pkg.id != prog.root_pkg_id) continue;
        for (const auto& file : pkg.files) {
            if (file.kind == SourceKind::Ordinary) continue;
            for (const auto& decl : file.ast.decls) {
                const auto* fn = std::get_if<FuncDecl>(&decl.node);
                if (fn && !fn->receiver && !fn->is_extern && !fn->is_intrinsic &&
                    fn->name.starts_with("bench_")) {
                    return true;
                }
            }
        }
    }
    return false;
}

// should_run, when given, sees the loaded program before it is built; returning
// false skips the package, which counts as success.
std::expected<int, std::string> run_compiled(
    const CompileOptions& opts, EntryMode entry_mode, std::string_view temp_prefix,
    const std::function<bool(const Program&)>& should_run = {}) {
    CompileOptions build_opts = opts;
    TempFileGuard bin_guard{make_temp_path(temp_prefix, "")};
    build_opts.output_path = bin_guard.path;
    build_opts.emit_ir = false;
    build_opts.check_only = false;
    build_opts.entry_mode = entry_mode;

    auto prog = ProgramLoader::load_entry(build_opts.input_path, entry_mode);
    if (!prog) return std::unexpected(prog.error());
    if (should_run && !should_run(*prog)) return 0;
    // Never stripped: a failing run or test needs its stack trace.
    auto compiled = compile_loaded(*prog, build_opts, false);
    if (!compiled) {
        return std::unexpected(compiled.error());
    }

    std::vector<std::string> args{bin_guard.path};
    args.insert(args.end(), opts.program_args.begin(), opts.program_args.end());
    return run_process(args, build_opts.test_results_fd);
}

struct SuiteResult {
    int exit_status = 0;
    size_t failed_packages = 0;
};

std::expected<SuiteResult, std::string> run_test_packages(
    const CompileOptions& opts, EntryMode entry_mode, std::string_view temp_prefix) {
    std::vector<std::string> packages;
    std::error_code ec;
    if (opts.recursive && std::filesystem::is_directory(opts.input_path, ec)) {
        auto discovered = ProgramLoader::discover_test_packages(opts.input_path, entry_mode);
        if (!discovered) return std::unexpected(discovered.error());
        packages = std::move(*discovered);
    } else {
        if (ec && ec != std::errc::no_such_file_or_directory && ec != std::errc::not_a_directory) {
            return std::unexpected(std::format("cannot inspect '{}': {}", opts.input_path, ec.message()));
        }
        packages.push_back(opts.input_path);
    }

    const bool benchmarking = entry_mode == EntryMode::Benchmark;
    if (benchmarking && packages.empty()) std::cout << "No benchmarks found\n";

    CompileOptions package_opts = opts;
    SuiteResult suite_result;
    size_t announced_packages = 0;
    for (const auto& package : packages) {
        // Across several packages, name each one that has benchmarks and skip the rest.
        bool announced = false;
        auto announce = [&] {
            if (announced) return;
            announced = true;
            ++announced_packages;
            std::cout << "==> " << package << '\n' << std::flush;
        };
        std::function<bool(const Program&)> should_run;
        if (benchmarking && packages.size() > 1) {
            should_run = [&](const Program& prog) {
                if (!has_benchmarks(prog)) return false;
                announce();
                return true;
            };
        }
        package_opts.input_path = package;
        auto result = run_compiled(package_opts, entry_mode, temp_prefix, should_run);
        const int status = result.value_or(1);
        if (status == 0) continue;

        if (benchmarking && packages.size() == 1 && !result) {
            return std::unexpected(result.error());
        }
        if (benchmarking && packages.size() > 1) announce();
        if (!benchmarking) {
            std::cout << "✗ " << package << '\n' << std::flush;
        }
        if (!result) print_diagnostic(result.error());
        ++suite_result.failed_packages;
        if (suite_result.exit_status == 0) suite_result.exit_status = status;
    }
    if (benchmarking && packages.size() > 1 && announced_packages == 0) {
        std::cout << "No benchmarks found\n";
    }
    return suite_result;
}

} // namespace

std::expected<int, std::string> run_file(const CompileOptions& opts) {
    return run_compiled(opts, EntryMode::Main, "baf_run");
}

std::expected<int, std::string> test_package(const CompileOptions& opts) {
    // Keep outcomes separate from stdout, which tests can write to directly.
    int fd = ::memfd_create("baf-test-results", MFD_CLOEXEC);
    if (fd >= 0 && fd < 3) {
        const int results_fd = ::fcntl(fd, F_DUPFD_CLOEXEC, 3);
        ::close(fd);
        fd = results_fd;
    }
    if (fd < 0) return std::unexpected("cannot create test results file");
    TestResultsFile results_file{fd};

    CompileOptions test_opts = opts;
    test_opts.test_results_fd = results_file.fd;
    auto result = run_test_packages(test_opts, EntryMode::Test, "baf_test");
    if (!result) return std::unexpected(result.error());

    size_t passed = 0;
    size_t failed = 0;
    char results[4096];
    for (off_t offset = 0;;) {
        const auto count = ::pread(results_file.fd, results, sizeof(results), offset);
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) return std::unexpected("cannot read test results");
        if (count == 0) break;
        for (ssize_t i = 0; i < count; ++i) {
            passed += results[i] == 'P';
            failed += results[i] == 'F';
        }
        offset += count;
    }
    std::cout << passed << " passed, " << failed << " failed";
    if (result->failed_packages > 0) {
        std::cout << ", " << result->failed_packages
                  << (result->failed_packages == 1 ? " package failed" : " packages failed");
    }
    std::cout << '\n';
    if (result->exit_status != 0) return result->exit_status;
    return failed > 0 ? 1 : 0;
}

std::expected<int, std::string> bench_package(const CompileOptions& opts) {
    return run_test_packages(opts, EntryMode::Benchmark, "baf_bench")
        .transform([](const SuiteResult& result) { return result.exit_status; });
}

} // namespace baf_lang
