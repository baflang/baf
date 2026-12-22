#pragma once

#include <cstdint>
#include <format>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace baf_lang {

struct SourceLoc {
    uint32_t line = 1;
    uint32_t col = 1;
    uint32_t offset = 0;
};

struct SourceSpan {
    SourceLoc start;
    SourceLoc end;
};

enum class DiagnosticLevel {
    Error,
    Warning,
};

struct Diagnostic {
    DiagnosticLevel level = DiagnosticLevel::Error;
    SourceSpan span;
    std::string message;
    std::string file;
};

class DiagnosticEngine {
public:
    void report_error(SourceSpan span, std::string message) {
        diags_.push_back(Diagnostic{DiagnosticLevel::Error, span, std::move(message), std::string(file_)});
        has_errors_ = true;
    }

    void report_error(SourceLoc loc, std::string message) {
        report_error(SourceSpan{loc, loc}, std::move(message));
    }

    void report_warning(SourceSpan span, std::string message) {
        diags_.push_back(Diagnostic{DiagnosticLevel::Warning, span, std::move(message), std::string(file_)});
        has_warnings_ = true;
    }

    [[nodiscard]] bool has_errors() const noexcept { return has_errors_; }
    [[nodiscard]] bool has_warnings() const noexcept { return has_warnings_; }
    [[nodiscard]] const std::vector<Diagnostic>& diagnostics() const noexcept { return diags_; }

    void set_file(std::string_view file) noexcept { file_ = file; }
    [[nodiscard]] std::string_view file() const noexcept { return file_; }

    struct FileScope {
        DiagnosticEngine& diag;
        std::string_view previous;

        FileScope(DiagnosticEngine& engine, std::string_view file)
            : diag(engine), previous(std::exchange(diag.file_, file)) {}
        ~FileScope() { diag.set_file(previous); }
    };

    [[nodiscard]] std::string format_all(std::string_view filename, bool color = false) const {
        return format_filtered(filename, false, color);
    }

    [[nodiscard]] std::string format_warnings(std::string_view filename, bool color = false) const {
        return format_filtered(filename, true, color);
    }

private:
    [[nodiscard]] std::string format_filtered(std::string_view filename, bool warnings_only, bool color) const {
        std::string out;
        for (const auto& d : diags_) {
            if (warnings_only && d.level != DiagnosticLevel::Warning) continue;
            const char* lvl = (d.level == DiagnosticLevel::Error)
                                  ? "error"
                                  : (color ? "\033[1;33mwarning\033[0m" : "warning");
            out += std::format("{}:{}:{}: {}: {}\n",
                               d.file.empty() ? filename : d.file,
                               d.span.start.line, d.span.start.col, lvl, d.message);
        }
        return out;
    }

    std::string_view file_;
    std::vector<Diagnostic> diags_;
    bool has_errors_ = false;
    bool has_warnings_ = false;
};

} // namespace baf_lang
