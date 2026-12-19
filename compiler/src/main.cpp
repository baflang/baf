#include "driver/driver.hpp"
#include "driver/project.hpp"
#include "format/format_command.hpp"

#include <iostream>
#include <print>
#include <sstream>
#include <string>
#include <string_view>

namespace {

void print_usage() {
    std::println(stderr,
                 "Usage:\n"
                 "  baf build [path] [-o <out>] [--debug | --optimized | -O] [--strip | --no-strip] [--emit-ir]\n"
                 "            [--report-escapes]\n"
                 "  baf run [path] [--debug | --optimized | -O] [-- <args>...]\n"
                 "  baf test [path] [--debug | --optimized | -O] [--no-recursive]\n"
                 "  baf bench [path] [--debug | --optimized | -O] [--no-recursive]\n"
                 "  baf check [path] [--overlay [--hover-info]] [--report-escapes]\n"
                 "  baf fmt [--check] [path ...]\n"
                 "  baf fmt --stdin [filename]\n"
                 "  baf resolve-import <import-path>\n"
                 "  baf version\n\n"
                 "Baf finds baf.toml in the working directory or its nearest parent.\n"
                 "baf build, run, check, test and bench use the package in '.' when no path is given.\n"
                 "baf test, baf bench and baf fmt search a directory tree, starting at '.' when no path is given.\n"
                 "Without -o, baf build names the executable after the last element of the project name in baf.toml\n"
                 "when building the project root, otherwise after the package directory or the file.\n"
                 "baf build and baf bench default to optimized code for the host CPU.\n"
                 "baf build --strip leaves out debug info, and with it panic stack traces; --no-strip keeps it.\n"
                 "Without either, baf build follows 'strip' in the [build] table of baf.toml (default false).\n"
                 "baf run and baf test default to debug builds for a generic CPU.\n"
                 "Use --no-recursive to limit tests or benchmarks to one package.\n"
                 "baf build and baf check --report-escapes report heap escapes to stderr.\n"
                 "baf check --overlay checks the package using a JSON object of path-to-source overrides from stdin.\n"
                 "Use --hover-info with --overlay to print JSON hover information for lambda parameters and arrows.");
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
    if (cmd == "build" || cmd == "bench") {
        opts.profile = baf_lang::BuildProfile::Optimized;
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
            std::cerr << res.error();
            if (!res.error().empty() && res.error().back() != '\n') {
                std::cerr << '\n';
            }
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
