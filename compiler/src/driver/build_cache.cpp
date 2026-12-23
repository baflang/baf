#include "driver/build_cache.hpp"

#include "driver/driver.hpp"
#include "driver/loader.hpp"

#include <llvm/ADT/StringExtras.h>
#include <llvm/ADT/StringMap.h>
#include <llvm/Support/SHA256.h>
#include <llvm/TargetParser/Host.h>

#include <cstdlib>
#include <format>
#include <fstream>
#include <link.h>
#include <map>
#include <sys/stat.h>

namespace fs = std::filesystem;

namespace baf_lang {

namespace {

fs::path cache_directory() {
    if (const char* dir = std::getenv("BAF_CACHE_DIR"); dir && *dir) {
        if (std::string_view(dir) == "off") return {};
        return fs::path(dir) / "objects-v1";
    }
    if (const char* dir = std::getenv("XDG_CACHE_HOME"); dir && *dir) {
        return fs::path(dir) / "baf" / "objects-v1";
    }
    if (const char* home = std::getenv("HOME"); home && *home) {
        return fs::path(home) / ".cache" / "baf" / "objects-v1";
    }
    return {};
}

void hash_field(llvm::SHA256& hash, std::string_view field) {
    // Prefix the byte length so adjacent fields cannot alias each other.
    hash.update(std::to_string(field.size()));
    hash.update(":");
    hash.update(field);
}

void hash_number(llvm::SHA256& hash, auto number) {
    hash_field(hash, std::to_string(number));
}

// This cache is local to the machine. Include the executable and every loaded
// shared library (including LLVM and LLD), so a compiler or toolchain rebuild
// invalidates cached objects even when the reported version has not changed.
bool hash_toolchain(llvm::SHA256& hash) {
    return ::dl_iterate_phdr([](struct dl_phdr_info* info, size_t, void* data) {
        std::string_view name(info->dlpi_name);
        if (name.starts_with("linux-vdso") || name.starts_with("linux-gate")) return 0;
        const char* path = name.empty() ? "/proc/self/exe" : info->dlpi_name;
        struct stat st{};
        if (::stat(path, &st) != 0) return 1;
        auto& hash = *static_cast<llvm::SHA256*>(data);
        hash_field(hash, path);
        hash_field(hash, std::format("{}:{}:{}:{}:{}:{}:{}", st.st_dev, st.st_ino, st.st_size,
                                     st.st_mtim.tv_sec, st.st_mtim.tv_nsec, st.st_ctim.tv_sec, st.st_ctim.tv_nsec));
        return 0;
    }, &hash) == 0;
}

bool copy_objects(const fs::path& source, const fs::path& object, const fs::path& runtime_object) {
    std::error_code ec;
    if (!fs::copy_file(source / "program.o", object, fs::copy_options::overwrite_existing, ec)) return false;
    return runtime_object.empty() || fs::copy_file(source / "runtime.o", runtime_object,
                                                  fs::copy_options::overwrite_existing, ec);
}

constexpr std::string_view kLibrariesFile = "libraries";

} // namespace

fs::path build_cache_entry(const Program& prog, const CompileOptions& opts) {
    // Diagnostic and IR requests must always execute the compiler passes.
    if (opts.check_only || opts.emit_ir || opts.report_escapes) return {};
    const auto directory = cache_directory();
    if (directory.empty()) return {};

    llvm::SHA256 hash;
    if (!hash_toolchain(hash)) return {};
    hash_field(hash, llvm::sys::getDefaultTargetTriple());
    hash_number(hash, static_cast<int>(opts.profile));
    const std::string_view target_cpu =
        opts.target_cpu.empty() ? std::string_view("generic") : std::string_view(opts.target_cpu);
    hash_field(hash, target_cpu);
    if (target_cpu == "native") {
        hash_field(hash, llvm::sys::getHostCPUName());
        std::map<std::string, bool> features;
        for (const auto& feature : llvm::sys::getHostCPUFeatures()) {
            features.emplace(feature.getKey().str(), feature.getValue());
        }
        hash_number(hash, features.size());
        for (const auto& [name, enabled] : features) {
            hash_field(hash, name);
            hash_number(hash, enabled);
        }
    }
    hash_field(hash, opts.input_path); // Also used as LLVM's module identifier.
    hash_number(hash, static_cast<int>(prog.entry_mode));
    hash_number(hash, opts.test_results_fd); // The test wrapper embeds this descriptor.
    hash_number(hash, prog.root_pkg_id);
    hash_number(hash, prog.gc.goal_percent); // Compiled into the startup code.
    hash_number(hash, prog.gc.memory_limit);
    hash_number(hash, prog.packages.size());
    for (const auto& pkg : prog.packages) {
        hash_number(hash, pkg.id);
        hash_field(hash, pkg.dir);
        hash_field(hash, pkg.name);
        hash_field(hash, pkg.std_package_path);
        hash_number(hash, pkg.files.size());
        for (const auto& file : pkg.files) {
            hash_field(hash, file.path);
            hash_field(hash, file.source_path); // Panics and source.Location show it.
            hash_number(hash, static_cast<int>(file.kind));
            // The loader hashes the same bytes it parses. A concurrent edit can
            // never associate an object with a newer, uncompiled source version.
            hash.update(file.source_hash);
            std::map<std::string, size_t> imports;
            if (auto it = pkg.file_imports.find(&file.ast); it != pkg.file_imports.end()) {
                imports.insert(it->second.begin(), it->second.end());
            }
            hash_number(hash, imports.size());
            for (const auto& [alias, id] : imports) {
                hash_field(hash, alias);
                hash_number(hash, id);
            }
        }
    }
    return directory / llvm::toHex(hash.final(), true);
}

bool restore_cached_objects(const fs::path& entry, const std::string& object,
                            const std::string& runtime_object, std::vector<std::string>& libraries) {
    if (entry.empty() || !copy_objects(entry, object, runtime_object)) return false;
    libraries.clear();
    std::ifstream file(entry / kLibrariesFile);
    for (std::string line; std::getline(file, line);) libraries.push_back(line);
    return true;
}

void store_cached_objects(const fs::path& entry, const std::string& object,
                          const std::string& runtime_object, const std::vector<std::string>& libraries) {
    if (entry.empty()) return;
    std::error_code ec;
    fs::create_directories(entry.parent_path(), ec);
    if (ec || fs::exists(entry, ec)) return;

    // Stage both objects in a private directory on the same filesystem. An
    // atomic rename publishes the complete entry, including for concurrent builds.
    auto staging_name = (entry.parent_path() / "build-XXXXXX").string();
    if (::mkdtemp(staging_name.data()) == nullptr) return;
    const fs::path staging(staging_name);
    fs::copy_file(object, staging / "program.o", ec);
    if (!ec && !runtime_object.empty()) {
        fs::copy_file(runtime_object, staging / "runtime.o", ec);
    }
    if (!ec && !libraries.empty()) {
        std::ofstream file(staging / kLibrariesFile);
        for (const auto& library : libraries) file << library << '\n';
        if (!file.flush()) ec = std::make_error_code(std::errc::io_error);
    }
    if (!ec) fs::rename(staging, entry, ec);
    fs::remove_all(staging, ec);
}

} // namespace baf_lang
