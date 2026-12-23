#pragma once

#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace baf_lang {

struct CompileOptions;
struct Program;

// Cache entries hold the complete set of objects from a successful build.
// An empty path means caching is disabled or the compiler identity is unavailable.
[[nodiscard]] std::filesystem::path build_cache_entry(const Program& prog, const CompileOptions& opts);
[[nodiscard]] bool restore_cached_objects(const std::filesystem::path& entry, const std::string& object,
                                          std::vector<std::string>& libraries);
void store_cached_objects(const std::filesystem::path& entry, const std::string& object,
                          const std::vector<std::string>& libraries);

// The directory for the compiled runtime of prog, which depends only on the
// sources of std/runtime and the compiler.
[[nodiscard]] std::filesystem::path runtime_cache_entry(const Program& prog);
// Publishes the files that build writes to the directory it gets, if it returns true.
void store_runtime(const std::filesystem::path& entry, const std::function<bool(const std::filesystem::path&)>& build);

} // namespace baf_lang
