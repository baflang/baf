#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace baf_lang {

struct CompileOptions;
struct Program;

// Cache entries hold the complete set of objects from a successful build.
// An empty path means caching is disabled or the compiler identity is unavailable.
[[nodiscard]] std::filesystem::path build_cache_entry(const Program& prog, const CompileOptions& opts);
[[nodiscard]] bool restore_cached_objects(const std::filesystem::path& entry,
                                          const std::string& object, const std::string& runtime_object,
                                          std::vector<std::string>& libraries);
void store_cached_objects(const std::filesystem::path& entry,
                          const std::string& object, const std::string& runtime_object,
                          const std::vector<std::string>& libraries);

} // namespace baf_lang
