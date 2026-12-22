#include "driver/driver.hpp"
#include "driver/project.hpp"
#include "format/format_command.hpp"

#include <cctype>
#include <cstdlib>
#include <iostream>
#include <print>
#include <sstream>
#include <string>
#include <string_view>
#include <unistd.h>

namespace {

bool stderr_wants_color() noexcept {
    if (::isatty(STDERR_FILENO) == 0) return false;
    const char* no_color = std::getenv("NO_COLOR");
    if (no_color != nullptr && no_color[0] != '\0') return false;
    const char* term = std::getenv("TERM");
    return term == nullptr || std::string_view(term) != "dumb";
}

void print_error_output(std::string_view text) {
    if (text.empty()) return;
    const bool color = stderr_wants_color();
    size_t pos = 0;
    while (pos < text.size()) {
        const size_t nl = text.find('\n', pos);
        const std::string_view line = (nl == std::string_view::npos) ? text.substr(pos) : text.substr(pos, nl - pos);
        bool colorized = false;
        if (color) {
            constexpr std::string_view marker = ": warning: ";
            const size_t m = line.find(marker);
            if (m != std::string_view::npos && m > 0) {
                size_t col_start = m;
                while (col_start > 0 && std::isdigit(static_cast<unsigned char>(line[col_start - 1]))) {
                    --col_start;
                }
                if (col_start < m && col_start > 1 && line[col_start - 1] == ':') {
                    size_t line_start = col_start - 1;
                    while (line_start > 0 && std::isdigit(static_cast<unsigned char>(line[line_start - 1]))) {
                        --line_start;
                    }
                    if (line_start < col_start - 1 && line_start > 0 && line[line_start - 1] == ':') {
                        std::cerr << line.substr(0, m + 2) << "\033[1;33mwarning\033[0m"
                                  << line.substr(m + 9) << '\n';
                        colorized = true;
                    }
                }
            }
        }
        if (!colorized) {
            std::cerr << line << '\n';
        }
        if (nl == std::string_view::npos) break;
        pos = nl + 1;
    }
}

void print_usage() {
    std::println(stderr,
                 "Usage:\n"
                 "  baf new <name>\n"
                 "  baf build [path] [-o <out>] [--debug | --optimized | -O] [--cpu <cpu>] [--strip | --no-strip] [--emit-ir]\n"
                 "            [--report-escapes]\n"
                 "  baf run [path] [--debug | --optimized | -O] [--cpu <cpu>] [-- <args>...]\n"
                 "  baf test [path] [--debug | --optimized | -O] [--cpu <cpu>] [--no-recursive]\n"
                 "  baf bench [path] [--debug | --optimized | -O] [--cpu <cpu>] [--no-recursive]\n"
                 "  baf check [path] [--overlay [--hover-info]] [--report-escapes]\n"
                 "  baf fmt [--check] [path ...]\n"
                 "  baf fmt --stdin [filename]\n"
                 "  baf resolve-import <import-path>\n"
                 "  baf version\n\n"
                 "baf new creates a project directory with baf.toml and main.baf.\n"
                 "Baf finds baf.toml in the working directory or its nearest parent.\n"
                 "baf build, run, check, test and bench use the package in '.' when no path is given.\n"
                 "baf test, baf bench and baf fmt search a directory tree, starting at '.' when no path is given.\n"
                 "Without -o, baf build names the executable after the last element of the project name in baf.toml\n"
                 "when building the project root, otherwise after the package directory or the file.\n"
                 "baf build defaults to optimized code for a generic CPU.\n"
                 "baf bench defaults to optimized code for the host CPU.\n"
                 "Use --cpu generic, --cpu native, or an LLVM CPU name (such as x86-64-v2 or x86-64-v3) to override.\n"
                 "baf build --strip leaves out debug info, and with it panic stack traces; --no-strip keeps it.\n"
                 "Without either, baf build follows 'strip' in the [build] table of baf.toml (default false).\n"
                 "baf run and baf test default to debug builds for a generic CPU.\n"
                 "Use --no-recursive to limit tests or benchmarks to one package.\n"
                 "baf build and baf check --report-escapes report heap escapes to stderr.\n"
                 "baf check --overlay checks the package using a JSON object of path-to-source overrides from stdin.\n"
                 "Use --hover-info with --overlay to print JSON hover information for local bindings and lambda arrows.");
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        print_usage();
        return 1;
    }

    std::string_view cmd = argv[1];
    if (cmd == "version" || cmd == "--version" || cmd == "-v") {
        std::println("baf {} (LLVM backend, debug & optimized profiles)", BAF_VERSION);
        return 0;
    }

    if (cmd == "help" || cmd == "--help" || cmd == "-h") {
        print_usage();
        return 0;
    }

    if (cmd == "new") {
        if (argc != 3) {
            std::println(stderr, "usage: baf new <name>");
            return 1;
        }
        if (auto result = baf_lang::create_project(argv[2]); !result) {
            std::println(stderr, "{}", result.error());
            return 1;
        }
        std::println("Created project '{}'", argv[2]);
        return 0;
    }

    if (cmd == "fmt") {
        return baf_lang::format_command(argc - 2, argv + 2);
    }

    if (cmd == "resolve-import") {
        if (argc != 3) {
            std::println(stderr, "usage: baf resolve-import <import-path>");
            return 1;
        }
        auto project = baf_lang::Project::load();
        if (!project) {
            std::println(stderr, "{}", project.error());
            return 1;
        }
        const auto package = project->resolve_import(argv[2], &project->manifest());
        if (!package) {
            std::println(stderr, "{}", package.error());
            return 1;
        }
        std::println("{}", package->dir.string());
        return 0;
    }

    baf_lang::CompileOptions opts;
    bool use_overlay = false;
    bool hover_info = false;
    if (cmd == "build") {
        opts.profile = baf_lang::BuildProfile::Optimized;
    } else if (cmd == "bench") {
        opts.profile = baf_lang::BuildProfile::Optimized;
        opts.target_cpu = "native";
    } else if (cmd == "check") {
        opts.check_only = true;
        opts.profile = baf_lang::BuildProfile::Optimized;
    } else if (cmd != "run" && cmd != "test") {
        std::println(stderr, "unknown command '{}'", cmd);
        print_usage();
        return 1;
    }

    for (int i = 2; i < argc; ++i) {
        std::string_view arg = argv[i];
        if (cmd == "run" && arg == "--") {
            while (++i < argc) {
                opts.program_args.emplace_back(argv[i]);
            }
            break;
        } else if (arg == "-o") {
            if (i + 1 >= argc) {
                std::println(stderr, "missing argument after '-o'");
                return 1;
            }
            opts.output_path = argv[++i];
        } else if (arg == "--optimized" || arg == "-O") {
            opts.profile = baf_lang::BuildProfile::Optimized;
        } else if (arg == "--debug") {
            opts.profile = baf_lang::BuildProfile::Debug;
        } else if (arg == "--cpu" && (cmd == "build" || cmd == "run" || cmd == "test" || cmd == "bench")) {
            if (i + 1 >= argc) {
                std::println(stderr, "missing argument after '--cpu'");
                return 1;
            }
            opts.target_cpu = argv[++i];
            if (opts.target_cpu.empty()) {
                std::println(stderr, "empty CPU name after '--cpu'");
                return 1;
            }
        } else if ((arg == "--strip" || arg == "--no-strip") && cmd == "build") {
            opts.strip = arg == "--strip";
        } else if (arg == "--emit-ir") {
            opts.emit_ir = true;
        } else if (arg == "--report-escapes" && (cmd == "build" || cmd == "check")) {
            opts.report_escapes = true;
        } else if (arg == "--no-recursive" && (cmd == "test" || cmd == "bench")) {
            opts.recursive = false;
        } else if (arg == "--overlay" && cmd == "check") {
            use_overlay = true;
        } else if (arg == "--hover-info" && cmd == "check") {
            hover_info = true;
        } else if (!arg.empty() && arg[0] == '-') {
            std::println(stderr, "unknown flag '{}'", arg);
            return 1;
        } else if (opts.input_path.empty()) {
            opts.input_path = std::string(arg);
        } else {
            std::println(stderr, "unexpected positional argument '{}'", arg);
            return 1;
        }
    }

    if (opts.input_path.empty()) {
        opts.input_path = ".";
    }

    if (cmd == "run" || cmd == "test" || cmd == "bench") {
        auto run = cmd == "test" ? baf_lang::test_package :
                   cmd == "bench" ? baf_lang::bench_package : baf_lang::run_file;
        auto res = run(opts);
        if (!res) {
            print_error_output(res.error());
            return 1;
        }
        return *res;
    }

    if (hover_info && !use_overlay) {
        std::println(stderr, "'--hover-info' requires '--overlay'");
        return 1;
    }
    if (use_overlay) {
        std::ostringstream input;
        input << std::cin.rdbuf();
        auto res = baf_lang::check_editor_file(opts, input.str(), hover_info);
        if (res) {
            std::cout << *res;
            return 0;
        }
        std::cerr << res.error();
        if (!res.error().empty() && res.error().back() != '\n') std::cerr << '\n';
        return 1;
    }

    auto res = baf_lang::compile_file(opts);
    if (!res) {
        std::cerr << res.error();
        if (!res.error().empty() && res.error().back() != '\n') {
            std::cerr << '\n';
        }
        return 1;
    }
    return 0;
}
