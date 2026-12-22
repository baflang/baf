#include "format/format_command.hpp"
#include "format/formatter.hpp"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <print>
#include <set>
#include <sstream>
#include <vector>
#include <unistd.h>

namespace baf_lang {
namespace {

namespace fs = std::filesystem;

void print_usage() {
    std::println(stderr, "Usage: baf fmt [--check] [path ...]\n"
                         "       baf fmt --stdin [filename]\n"
                         "Format .baf files in place, recursively for directories (defaults to '.').\n"
                         "Use --check to list files that need formatting and return a nonzero status.\n"
                         "Use --stdin to format source from stdin and write it to stdout.");
}

bool collect_files(const fs::path& path, std::set<fs::path>& files) {
    std::error_code ec;
    auto status = fs::status(path, ec);
    if (ec) {
        std::println(stderr, "cannot inspect '{}': {}", path.string(), ec.message());
        return false;
    }
    if (fs::is_regular_file(status) && path.extension() == ".baf") {
        files.insert(fs::absolute(path).lexically_normal());
        return true;
    }
    if (!fs::is_directory(status)) {
        std::println(stderr, "expected a .baf file or directory: '{}'", path.string());
        return false;
    }

    const fs::recursive_directory_iterator end;
    for (fs::recursive_directory_iterator it(path, ec); !ec && it != end; it.increment(ec)) {
        const auto entry_status = it->symlink_status(ec);
        if (fs::is_directory(entry_status)) {
            if (it->path().filename().string().starts_with('.')) {
                it.disable_recursion_pending();
            }
        } else if (fs::is_regular_file(entry_status) && it->path().extension() == ".baf") {
            files.insert(fs::absolute(it->path()).lexically_normal());
        }
    }
    if (ec) {
        std::println(stderr, "cannot read directory '{}': {}", path.string(), ec.message());
        return false;
    }
    return true;
}

bool replace_file(const fs::path& path, std::string_view source) {
    // Stage the replacement beside the source file so a failed write cannot
    // truncate it. Resolve explicit symlinks to keep the link itself intact.
    std::error_code ec;
    const auto target = fs::canonical(path, ec);
    if (ec) {
        std::println(stderr, "cannot resolve '{}': {}", path.string(), ec.message());
        return false;
    }
    const auto permissions = fs::status(target, ec).permissions();
    if (ec) {
        std::println(stderr, "cannot inspect '{}': {}", path.string(), ec.message());
        return false;
    }
    auto temporary = (target.parent_path() / ".baf-fmt-XXXXXX").string();
    const int fd = ::mkstemp(temporary.data());
    if (fd < 0) {
        std::println(stderr, "cannot create temporary file for '{}': {}", path.string(), std::strerror(errno));
        return false;
    }

    auto* output = ::fdopen(fd, "wb");
    bool written = false;
    if (output) {
        written = std::fwrite(source.data(), 1, source.size(), output) == source.size();
        written = std::fclose(output) == 0 && written;
    } else {
        ::close(fd);
    }
    if (written) fs::permissions(temporary, permissions, ec);
    if (written && !ec) fs::rename(temporary, target, ec);
    if (!written || ec) {
        std::println(stderr, "cannot write '{}'{}", path.string(), ec ? ": " + ec.message() : "");
        std::error_code ignored;
        fs::remove(temporary, ignored);
        return false;
    }
    return true;
}

bool format_file(const fs::path& path, bool check) {
    std::ifstream input(path, std::ios::binary);
    std::ostringstream buffer;
    if (!input) {
        std::println(stderr, "cannot open '{}'", path.string());
        return false;
    }
    buffer << input.rdbuf();
    if (input.bad() || buffer.bad()) {
        std::println(stderr, "cannot read '{}'", path.string());
        return false;
    }
    input.close();

    auto source = buffer.str();
    auto result = format_source(source, path.string());
    if (!result) {
        std::cerr << result.error();
        return false;
    }
    if (*result == source) return true;
    if (check) {
        std::println("{}", path.string());
        return false;
    }

    if (!replace_file(path, *result)) return false;
    std::println("{}", path.string());
    return true;
}

} // namespace

int format_command(int argc, char** argv) {
    bool check = false;
    bool use_stdin = false;
    bool positional = false;
    std::vector<fs::path> paths;
    for (int i = 0; i < argc; ++i) {
        std::string_view arg = argv[i];
        if (!positional && arg == "--") {
            positional = true;
        } else if (!positional && (arg == "-h" || arg == "--help")) {
            print_usage();
            return 0;
        } else if (!positional && arg == "--check") {
            check = true;
        } else if (!positional && arg == "--stdin") {
            use_stdin = true;
        } else if (!positional && arg.starts_with('-')) {
            std::println(stderr, "unknown flag '{}'", arg);
            return 1;
        } else {
            paths.emplace_back(arg);
        }
    }

    if (use_stdin) {
        if (check || paths.size() > 1) {
            print_usage();
            return 1;
        }
        std::ostringstream source;
        source << std::cin.rdbuf();
        if (std::cin.bad() || source.bad()) {
            std::println(stderr, "cannot read stdin");
            return 1;
        }
        auto result = format_source(source.str(), paths.empty() ? "<stdin>" : paths.front().string());
        if (!result) {
            std::cerr << result.error();
            return 1;
        }
        std::cout << *result;
        return std::cout ? 0 : 1;
    }

    if (paths.empty()) paths.emplace_back(".");
    std::set<fs::path> files;
    bool success = true;
    for (const auto& path : paths) {
        if (!collect_files(path, files)) success = false;
    }
    for (const auto& path : files) {
        if (!format_file(path, check)) success = false;
    }
    return success ? 0 : 1;
}

} // namespace baf_lang
