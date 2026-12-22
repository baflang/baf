#include "format/formatter.hpp"

#include "lexer/lexer.hpp"
#include "parser/parser.hpp"

#include <algorithm>
#include <format>
#include <unordered_map>
#include <vector>

namespace baf_lang {
namespace {

using K = TokenKind;
using R = SyntaxRole;

constexpr size_t no_match = static_cast<size_t>(-1);

struct Piece {
    K kind;
    R role;
    SourceSpan span;
    bool comment = false;
    size_t match = no_match;
    bool multiline = false;
    bool removed = false;
    bool add_comma = false;
};

bool opens(const Piece& p) {
    return p.kind == K::LParen || p.kind == K::LBracket || p.kind == K::LBrace ||
           p.role == R::GenericList;
}

bool closes(const Piece& p) {
    return p.kind == K::RParen || p.kind == K::RBracket || p.kind == K::RBrace ||
           p.role == R::GenericClose;
}

bool is_block(R role) {
    return role == R::Block || role == R::SwitchBlock || role == R::ClauseBlock;
}

bool is_list(R role) {
    return role == R::List || role == R::AttachedList || role == R::GenericList ||
           role == R::Literal || role == R::AttachedLiteral;
}

std::string_view spelling(std::string_view source, const Piece& p) {
    return source.substr(p.span.start.offset, p.span.end.offset - p.span.start.offset);
}

std::vector<Piece> collect_pieces(const std::vector<Token>& tokens, const std::vector<R>& roles,
                                  const std::vector<SourceSpan>& comments) {
    std::vector<Piece> pieces;
    size_t comment = 0;
    for (size_t i = 0; i < tokens.size(); ++i) {
        const auto& token = tokens[i];
        while (comment < comments.size() && comments[comment].start.offset < token.span.start.offset) {
            pieces.push_back({K::Error, R::None, comments[comment++], true});
        }
        if (token.is_asi || token.kind == K::Eof) continue;
        if (token.kind == K::Shr && roles[i] == R::GenericClose) {
            // The lexer combines adjacent generic closers into a shift token.
            auto middle = token.span.start;
            ++middle.col;
            ++middle.offset;
            pieces.push_back({K::Gt, R::GenericClose, {token.span.start, middle}});
            pieces.push_back({K::Gt, R::GenericClose, {middle, token.span.end}});
        } else {
            pieces.push_back({token.kind, roles[i], token.span});
        }
    }
    return pieces;
}

bool arrange_groups(std::vector<Piece>& pieces) {
    std::vector<size_t> stack;
    for (size_t i = 0; i < pieces.size(); ++i) {
        auto& p = pieces[i];
        if (opens(p)) {
            stack.push_back(i);
        } else if (closes(p)) {
            if (stack.empty()) return false;
            auto& open = pieces[stack.back()];
            if ((open.kind == K::LParen && p.kind != K::RParen) ||
                (open.kind == K::LBracket && p.kind != K::RBracket) ||
                (open.kind == K::LBrace && p.kind != K::RBrace) ||
                (open.role == R::GenericList && p.role != R::GenericClose)) {
                return false;
            }
            open.match = i;
            p.match = stack.back();
            stack.pop_back();

            // Only breaks between direct elements make a list multiline.
            // A call with an inline lambda can still end in "})".
            size_t last = p.match;
            for (size_t j = last + 1; j <= i;) {
                const auto& child = pieces[j];
                if (child.span.start.line > pieces[last].span.end.line ||
                    (child.comment && child.span.start.line != child.span.end.line)) {
                    open.multiline = true;
                }
                last = opens(child) ? child.match : j;
                j = last + 1;
            }
            if (is_block(open.role) || i == p.match + 1) {
                open.multiline = i != p.match + 1;
            }
            if (is_list(open.role)) {
                size_t last_code = i - 1;
                while (last_code > p.match && pieces[last_code].comment) --last_code;
                if (last_code == p.match) continue;
                if (open.multiline) {
                    if (pieces[last_code].kind != K::Comma) pieces[last_code].add_comma = true;
                } else if (pieces[last_code].kind == K::Comma) {
                    pieces[last_code].removed = true;
                }
            }
        }
    }
    return stack.empty();
}

bool has_blank_line(std::string_view gap) {
    size_t start = gap.find('\n');
    while (start != std::string_view::npos) {
        size_t end = gap.find('\n', start + 1);
        if (end == std::string_view::npos) return false;
        if (gap.substr(start + 1, end - start - 1).find_first_not_of(" \t\r") ==
            std::string_view::npos) {
            return true;
        }
        start = end;
    }
    return false;
}

size_t field_width(const StructField& field) {
    return field.name.size() + (field.is_public ? 4 : 0);
}

std::unordered_map<size_t, size_t> field_padding(std::string_view source, const File& file) {
    std::unordered_map<size_t, size_t> padding;
    for (const auto& decl : file.decls) {
        const auto* st = std::get_if<StructDecl>(&decl.node);
        if (!st) continue;
        for (size_t begin = 0; begin < st->fields.size();) {
            size_t end = begin + 1;
            size_t width = field_width(st->fields[begin]);
            for (; end < st->fields.size(); ++end) {
                const auto& prev = st->fields[end - 1];
                const auto& field = st->fields[end];
                const size_t gap_start = prev.span.end.offset;
                if (!field.attrs.empty() ||
                    has_blank_line(source.substr(gap_start, field.span.start.offset - gap_start))) {
                    break;
                }
                width = std::max(width, field_width(field));
            }
            for (size_t i = begin; i < end; ++i) {
                const auto& field = st->fields[i];
                padding[field.type->span.start.offset] = width - field_width(field) + 1;
            }
            begin = end;
        }
    }
    return padding;
}

bool needs_space(const Piece& a, const Piece& b) {
    if (b.comment) return true;
    if (b.kind == K::Semicolon) return a.kind == K::KwFor || a.kind == K::Semicolon;
    if (closes(b) || b.kind == K::Comma || (b.kind == K::Dot && b.role != R::VariantDot) || b.kind == K::Colon ||
        b.kind == K::PlusPlus || b.kind == K::MinusMinus) {
        return false;
    }
    if (a.comment) return true;
    if (a.kind == K::Dot || a.kind == K::At || a.kind == K::Ellipsis ||
        a.role == R::TypeBracketClose || a.role == R::SliceColon) {
        return false;
    }
    if (a.role == R::Prefix) {
        // Avoid joining two operators into ++, -- or &&.
        return a.kind == b.kind && (a.kind == K::Plus || a.kind == K::Minus || a.kind == K::Amp);
    }
    if (b.role == R::AttachedList || b.role == R::AttachedParen ||
        b.role == R::GenericList || b.role == R::AttachedLiteral ||
        b.role == R::IndexBracket || (a.kind == K::KwMap && b.kind == K::LBracket)) {
        return false;
    }
    if (opens(a)) return is_block(a.role);
    return true;
}

bool continues_line(const Piece& p) {
    if (p.comment || p.role == R::CaseColon || p.role == R::GenericClose) return false;
    switch (p.kind) {
    case K::Comma:
    case K::Assign:
    case K::ColonAssign:
    case K::PlusAssign:
    case K::MinusAssign:
    case K::StarAssign:
    case K::SlashAssign:
    case K::PercentAssign:
    case K::AmpAssign:
    case K::PipeAssign:
    case K::CaretAssign:
    case K::ShlAssign:
    case K::ShrAssign:
    case K::Plus:
    case K::Minus:
    case K::Star:
    case K::Slash:
    case K::Percent:
    case K::Eq:
    case K::Neq:
    case K::Lt:
    case K::Le:
    case K::Gt:
    case K::Ge:
    case K::AndAnd:
    case K::OrOr:
    case K::Amp:
    case K::Pipe:
    case K::Caret:
    case K::Shl:
    case K::Shr:
        return true;
    default:
        return false;
    }
}

void trim_horizontal(std::string& out) {
    while (!out.empty() && (out.back() == ' ' || out.back() == '\t' || out.back() == '\r')) {
        out.pop_back();
    }
}

struct Frame {
    size_t open;
    size_t base_indent;
    size_t content_indent;
    bool active_case = false;
};

class Printer {
public:
    Printer(std::string_view source, const std::vector<Piece>& pieces,
            const std::unordered_map<size_t, size_t>& padding)
        : source_(source), pieces_(pieces), padding_(padding) {}

    std::string print();

private:
    size_t indent() const {
        if (frames_.empty()) return 0;
        const auto& frame = frames_.back();
        return frame.content_indent + (frame.active_case ? 1 : 0);
    }

    void newline(size_t lines);
    void write_comment(const Piece& p);
    bool at_line_start() const { return out_.empty() || out_.back() == '\n'; }

    std::string_view source_;
    const std::vector<Piece>& pieces_;
    const std::unordered_map<size_t, size_t>& padding_;
    std::string out_;
    std::vector<Frame> frames_;
    size_t line_indent_ = 0;
};

void Printer::newline(size_t lines) {
    trim_horizontal(out_);
    if (out_.empty()) return;
    size_t existing = out_.back() == '\n' ? 1 : 0;
    if (existing && out_.size() > 1 && out_[out_.size() - 2] == '\n') ++existing;
    if (lines > existing) out_.append(lines - existing, '\n');
}

void Printer::write_comment(const Piece& p) {
    auto raw = spelling(source_, p);
    // Shift the indentation of a standalone block comment with its surrounding
    // code while preserving the relative layout of its text.
    size_t leading_size = p.span.start.col - 1;
    auto old_indent = source_.substr(p.span.start.offset - leading_size, leading_size);
    const bool standalone = old_indent.find_first_not_of(" \t") == std::string_view::npos;
    size_t start = 0;
    bool first = true;
    while (start < raw.size()) {
        size_t end = raw.find('\n', start);
        auto line = raw.substr(start, end - start);
        if (!first && standalone && line.starts_with(old_indent)) {
            line.remove_prefix(old_indent.size());
            if (line.find_first_not_of(" \t\r") != std::string_view::npos) {
                out_.append(line_indent_, '\t');
            }
        }
        out_ += line;
        trim_horizontal(out_);
        if (end == std::string_view::npos) break;
        out_ += '\n';
        first = false;
        start = end + 1;
    }
}

std::string Printer::print() {
    const Piece* previous = nullptr;
    const Piece* previous_code = nullptr;
    bool break_pending = false;
    for (size_t i = 0; i < pieces_.size(); ++i) {
        const auto& p = pieces_[i];
        if (p.removed) continue;
        if (p.kind == K::Semicolon && p.role != R::HeaderSemicolon) {
            break_pending = true;
            continue;
        }

        size_t line_breaks = previous && p.span.start.line > previous->span.end.line
            ? std::min<uint32_t>(2, p.span.start.line - previous->span.end.line) : 0;
        const bool inline_comment = p.comment && previous && line_breaks == 0;

        if (p.role == R::CaseStart && !frames_.empty()) {
            frames_.back().active_case = false;
            line_breaks = std::max<size_t>(line_breaks, 1);
        }

        size_t token_indent = indent();
        if (p.comment && !inline_comment && !frames_.empty() && frames_.back().active_case) {
            size_t next = i + 1;
            while (next < pieces_.size() && pieces_[next].comment) ++next;
            if (next < pieces_.size() && pieces_[next].role == R::CaseStart) {
                --token_indent;
            }
        }
        if (closes(p)) {
            const auto& open = pieces_[p.match];
            if (open.multiline && (is_list(open.role) || is_block(open.role))) {
                line_breaks = std::max<size_t>(line_breaks, 1);
            } else if (i == p.match + 1) {
                line_breaks = 0;
            }
            token_indent = frames_.back().base_indent;
            frames_.pop_back();
        }

        if (break_pending && !inline_comment) {
            line_breaks = std::max<size_t>(line_breaks, 1);
            break_pending = false;
        }

        if (line_breaks) newline(line_breaks);
        if (at_line_start()) {
            line_indent_ = token_indent;
            // An expression continued across lines within a statement.
            if (previous_code && line_breaks &&
                (frames_.empty() || is_block(pieces_[frames_.back().open].role)) &&
                continues_line(*previous_code) && !closes(p) && p.role != R::CaseStart) {
                ++line_indent_;
            }
            out_.append(line_indent_, '\t');
        } else if (previous) {
            const auto pad = padding_.find(p.span.start.offset);
            if (pad != padding_.end() && !previous->comment) {
                out_.append(pad->second, ' ');
            } else if (needs_space(*previous, p)) {
                out_ += ' ';
            }
        }

        if (p.comment) {
            write_comment(p);
        } else {
            out_ += spelling(source_, p);
            if (p.add_comma) out_ += ',';
            previous_code = &p;
        }
        if (opens(p)) {
            const bool indent_contents = p.multiline && p.role != R::SwitchBlock;
            const size_t base = is_block(p.role) ? token_indent : line_indent_;
            frames_.push_back({i, base, base + (indent_contents ? 1 : 0)});
            if (p.multiline && (is_list(p.role) || is_block(p.role))) break_pending = true;
        }
        if (p.role == R::CaseColon) {
            frames_.back().active_case = true;
            break_pending = true;
        }
        if (p.role == R::AttributeEnd) break_pending = true;
        previous = &p;
    }
    while (!out_.empty() && (out_.back() == '\n' || out_.back() == '\r' ||
                             out_.back() == '\t' || out_.back() == ' ')) {
        out_.pop_back();
    }
    out_ += '\n';
    return std::move(out_);
}

} // namespace

std::expected<std::string, std::string> format_source(std::string_view source, std::string_view filename) {
    DiagnosticEngine diag;
    std::vector<SourceSpan> comments;
    auto tokens = Lexer(source, diag, &comments).tokenize();
    if (diag.has_errors()) return std::unexpected(diag.format_all(filename));

    std::vector<SyntaxRole> roles(tokens.size());
    auto file = Parser(tokens, diag, roles).parse_file();
    if (!file) return std::unexpected(diag.format_all(filename));

    auto pieces = collect_pieces(tokens, roles, comments);
    if (!arrange_groups(pieces)) {
        return std::unexpected(std::format("{}: could not match source delimiters\n", filename));
    }

    auto padding = field_padding(source, *file);
    auto formatted = Printer(source, pieces, padding).print();

    // ASI makes line breaks part of the grammar. Check the result before
    // returning it to an editor or overwriting a source file.
    DiagnosticEngine check;
    auto result_tokens = Lexer(formatted, check).tokenize();
    if (check.has_errors() || !Parser(result_tokens, check).parse_file()) {
        return std::unexpected(std::format("{}: formatter produced invalid syntax\n{}", filename,
                                           check.format_all(filename)));
    }
    return formatted;
}

} // namespace baf_lang
