#pragma once

#include <expected>
#include <string>
#include <string_view>

namespace baf_lang {

// Formats a syntactically valid Baf source file without loading its package.
[[nodiscard]] std::expected<std::string, std::string> format_source(
    std::string_view source, std::string_view filename = "<stdin>");

} // namespace baf_lang
