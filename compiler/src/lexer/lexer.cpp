#include "lexer/lexer.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdlib>
#include <format>

namespace baf_lang {

namespace {

bool is_ident_start(char c) noexcept {
    unsigned char uc = static_cast<unsigned char>(c);
    return std::isalpha(uc) != 0 || c == '_';
}

bool is_ident_cont(char c) noexcept {
    unsigned char uc = static_cast<unsigned char>(c);
    return std::isalnum(uc) != 0 || c == '_';
}

bool is_hex_digit(char c) noexcept {
    unsigned char uc = static_cast<unsigned char>(c);
    return std::isxdigit(uc) != 0;
}

uint8_t hex_digit_val(char c) noexcept {
    if (c >= '0' && c <= '9') return static_cast<uint8_t>(c - '0');
    if (c >= 'a' && c <= 'f') return static_cast<uint8_t>(10 + (c - 'a'));
    return static_cast<uint8_t>(10 + (c - 'A'));
}

TokenKind keyword_or_ident(std::string_view s) noexcept {
    if (s == "import") return TokenKind::KwImport;
    if (s == "pub") return TokenKind::KwPub;
    if (s == "extern") return TokenKind::KwExtern;
    if (s == "intrinsic") return TokenKind::KwIntrinsic;
    if (s == "fn") return TokenKind::KwFn;
    if (s == "type") return TokenKind::KwType;
    if (s == "struct") return TokenKind::KwStruct;
    if (s == "interface") return TokenKind::KwInterface;
    if (s == "map") return TokenKind::KwMap;
    if (s == "range") return TokenKind::KwRange;
    if (s == "var") return TokenKind::KwVar;
    if (s == "const") return TokenKind::KwConst;
    if (s == "if") return TokenKind::KwIf;
    if (s == "else") return TokenKind::KwElse;
    if (s == "for") return TokenKind::KwFor;
    if (s == "return") return TokenKind::KwReturn;
    if (s == "break") return TokenKind::KwBreak;
    if (s == "continue") return TokenKind::KwContinue;
    if (s == "switch") return TokenKind::KwSwitch;
    if (s == "case") return TokenKind::KwCase;
    if (s == "default") return TokenKind::KwDefault;
    if (s == "defer") return TokenKind::KwDefer;
    if (s == "baf") return TokenKind::KwBaf;
    if (s == "attr") return TokenKind::KwAttr;
    if (s == "comptime") return TokenKind::KwComptime;
    if (s == "true") return TokenKind::KwTrue;
    if (s == "false") return TokenKind::KwFalse;
    if (s == "nil") return TokenKind::KwNil;
    if (s == "try") return TokenKind::KwTry;
    if (s == "catch") return TokenKind::KwCatch;
    if (s == "or") return TokenKind::KwOr;
    return TokenKind::Ident;
}

} // namespace

Lexer::Lexer(std::string_view source, DiagnosticEngine& diag, std::vector<SourceSpan>* comments)
    : src_(source), diag_(diag), comments_(comments) {}

bool Lexer::is_identifier(std::string_view text) noexcept {
    return !text.empty() && is_ident_start(text.front()) &&
           std::ranges::all_of(text.substr(1), is_ident_cont) && keyword_or_ident(text) == TokenKind::Ident;
}

char Lexer::peek(size_t ahead) const noexcept {
    if (pos_ + ahead >= src_.size()) {
        return '\0';
    }
    return src_[pos_ + ahead];
}

char Lexer::advance() noexcept {
    char c = src_[pos_++];
    if (c == '\n') {
        ++line_;
        col_ = 1;
    } else {
        ++col_;
    }
    return c;
}

bool Lexer::at_end() const noexcept {
    return pos_ >= src_.size();
}

SourceLoc Lexer::loc() const noexcept {
    return SourceLoc{line_, col_, static_cast<uint32_t>(pos_)};
}

bool Lexer::triggers_asi(TokenKind k) noexcept {
    switch (k) {
    case TokenKind::Ident:
    case TokenKind::IntLit:
    case TokenKind::FloatLit:
    case TokenKind::StringLit:
    case TokenKind::CharLit:
    case TokenKind::KwTrue:
    case TokenKind::KwFalse:
    case TokenKind::KwNil:
    case TokenKind::KwMap:
    case TokenKind::KwReturn:
    case TokenKind::KwBreak:
    case TokenKind::KwContinue:
    case TokenKind::PlusPlus:
    case TokenKind::MinusMinus:
    case TokenKind::RParen:
    case TokenKind::RBracket:
    case TokenKind::RBrace:
    case TokenKind::Gt:
    case TokenKind::Shr:
        return true;
    default:
        return false;
    }
}

void Lexer::skip_spaces_and_comments(bool& saw_newline) {
    saw_newline = false;
    while (!at_end()) {
        char c = peek();
        if (c == ' ' || c == '\t' || c == '\r') {
            advance();
        } else if (c == '\n') {
            saw_newline = true;
            advance();
        } else if (c == '/' && peek(1) == '/') {
            SourceLoc start = loc();
            advance();
            advance();
            while (!at_end() && peek() != '\n') {
                advance();
            }
            if (comments_) comments_->push_back({start, loc()});
            if (!at_end() && peek() == '\n') {
                saw_newline = true;
                advance();
            }
        } else if (c == '/' && peek(1) == '*') {
            SourceLoc start = loc();
            advance();
            advance();
            bool closed = false;
            while (!at_end()) {
                if (peek() == '*' && peek(1) == '/') {
                    advance();
                    advance();
                    closed = true;
                    break;
                }
                if (peek() == '\n') {
                    saw_newline = true;
                }
                advance();
            }
            if (comments_) comments_->push_back({start, loc()});
            if (!closed) {
                diag_.report_error(start, "unterminated block comment");
            }
        } else {
            break;
        }
    }
}

Token Lexer::lex_ident_or_keyword() {
    SourceLoc start = loc();
    size_t begin = pos_;
    while (!at_end() && is_ident_cont(peek())) {
        advance();
    }
    std::string_view text = src_.substr(begin, pos_ - begin);
    Token tok;
    tok.kind = keyword_or_ident(text);
    tok.span = SourceSpan{start, loc()};
    tok.lexeme = std::string(text);
    return tok;
}

Token Lexer::lex_number() {
    SourceLoc start = loc();
    size_t begin = pos_;
    bool is_float = false;
    bool is_hex = false;

    if (peek() == '0' && (peek(1) == 'x' || peek(1) == 'X')) {
        is_hex = true;
        advance();
        advance();
        if (!is_hex_digit(peek())) {
            diag_.report_error(start, "invalid hexadecimal literal");
            return Token{TokenKind::Error, SourceSpan{start, loc()}, std::string(src_.substr(begin, pos_ - begin)), 0, 0.0, {}, false};
        }
        while (!at_end() && is_hex_digit(peek())) {
            advance();
        }
    } else {
        while (!at_end() && std::isdigit(static_cast<unsigned char>(peek())) != 0) {
            advance();
        }
        if (peek() == '.' && std::isdigit(static_cast<unsigned char>(peek(1))) != 0) {
            is_float = true;
            advance();
            while (!at_end() && std::isdigit(static_cast<unsigned char>(peek())) != 0) {
                advance();
            }
        }
        if (peek() == 'e' || peek() == 'E') {
            is_float = true;
            advance();
            if (peek() == '+' || peek() == '-') {
                advance();
            }
            if (std::isdigit(static_cast<unsigned char>(peek())) == 0) {
                diag_.report_error(start, "invalid floating-point exponent");
            }
            while (!at_end() && std::isdigit(static_cast<unsigned char>(peek())) != 0) {
                advance();
            }
        }
    }

    std::string text(src_.substr(begin, pos_ - begin));
    Token tok;
    tok.span = SourceSpan{start, loc()};
    tok.lexeme = text;

    if (is_float) {
        tok.kind = TokenKind::FloatLit;
        double val = 0.0;
        auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), val);
        if (ec != std::errc{}) {
            diag_.report_error(tok.span, std::format("invalid float literal '{}'", text));
        }
        tok.float_val = val;
    } else {
        tok.kind = TokenKind::IntLit;
        uint64_t val = 0;
        std::string_view digits = is_hex ? std::string_view(text).substr(2) : std::string_view(text);
        int base = is_hex ? 16 : 10;
        auto [ptr, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), val, base);
        if (ec != std::errc{}) {
            diag_.report_error(tok.span, std::format("integer literal '{}' out of range", text));
        }
        tok.int_val = val;
    }
    return tok;
}

Token Lexer::lex_string() {
    SourceLoc start = loc();
    size_t begin = pos_;
    advance(); // consume opening '"'
    std::string val;
    bool closed = false;

    while (!at_end()) {
        char c = advance();
        if (c == '"') {
            closed = true;
            break;
        }
        if (c == '\n') {
            diag_.report_error(start, "unterminated string literal");
            break;
        }
        if (c == '\\') {
            if (at_end()) {
                diag_.report_error(start, "unterminated escape sequence in string literal");
                break;
            }
            char esc = advance();
            switch (esc) {
            case 'n': val.push_back('\n'); break;
            case 'r': val.push_back('\r'); break;
            case 't': val.push_back('\t'); break;
            case '\\': val.push_back('\\'); break;
            case '"': val.push_back('"'); break;
            case '0': val.push_back('\0'); break;
            default:
                diag_.report_error(loc(), std::format("unknown escape sequence '\\{}'", esc));
                val.push_back(esc);
                break;
            }
        } else {
            val.push_back(c);
        }
    }

    if (!closed) {
        diag_.report_error(start, "unterminated string literal");
    }

    Token tok;
    tok.kind = TokenKind::StringLit;
    tok.span = SourceSpan{start, loc()};
    tok.lexeme = std::string(src_.substr(begin, pos_ - begin));
    tok.str_val = std::move(val);
    return tok;
}

Token Lexer::lex_char() {
    SourceLoc start = loc();
    size_t begin = pos_;
    advance(); // consume opening '\''

    if (at_end() || peek() == '\n') {
        diag_.report_error(start, "unterminated character literal");
        return Token{TokenKind::Error, SourceSpan{start, loc()}, std::string(src_.substr(begin, pos_ - begin)), 0, 0.0, {}, false};
    }
    if (peek() == '\'') {
        advance();
        diag_.report_error(start, "empty character literal");
        return Token{TokenKind::Error, SourceSpan{start, loc()}, std::string(src_.substr(begin, pos_ - begin)), 0, 0.0, {}, false};
    }

    uint8_t ch_val = 0;
    char c = advance();
    if (c == '\\') {
        if (at_end() || peek() == '\n') {
            diag_.report_error(start, "unterminated escape sequence in character literal");
            return Token{TokenKind::Error, SourceSpan{start, loc()}, std::string(src_.substr(begin, pos_ - begin)), 0, 0.0, {}, false};
        }
        char esc = advance();
        switch (esc) {
        case 'n': ch_val = static_cast<uint8_t>('\n'); break;
        case 'r': ch_val = static_cast<uint8_t>('\r'); break;
        case 't': ch_val = static_cast<uint8_t>('\t'); break;
        case '\\': ch_val = static_cast<uint8_t>('\\'); break;
        case '\'': ch_val = static_cast<uint8_t>('\''); break;
        case '"': ch_val = static_cast<uint8_t>('"'); break;
        case '0': ch_val = static_cast<uint8_t>('\0'); break;
        case 'x': {
            if (!is_hex_digit(peek()) || !is_hex_digit(peek(1))) {
                diag_.report_error(loc(), "invalid hex escape in character literal");
                break;
            }
            char h1 = advance();
            char h2 = advance();
            ch_val = static_cast<uint8_t>((hex_digit_val(h1) << 4) | hex_digit_val(h2));
            break;
        }
        default:
            diag_.report_error(loc(), std::format("unknown escape sequence '\\{}'", esc));
            ch_val = static_cast<uint8_t>(esc);
            break;
        }
    } else {
        ch_val = static_cast<uint8_t>(c);
    }

    if (at_end() || peek() == '\n') {
        diag_.report_error(start, "unterminated character literal");
    } else if (peek() != '\'') {
        diag_.report_error(start, "character literal contains more than one byte");
        while (!at_end() && peek() != '\'' && peek() != '\n') {
            advance();
        }
        if (peek() == '\'') {
            advance();
        }
    } else {
        advance(); // closing '\''
    }

    Token tok;
    tok.kind = TokenKind::CharLit;
    tok.span = SourceSpan{start, loc()};
    tok.lexeme = std::string(src_.substr(begin, pos_ - begin));
    tok.int_val = ch_val;
    return tok;
}

Token Lexer::lex_operator_or_punct() {
    SourceLoc start = loc();
    char c = advance();
    TokenKind kind = TokenKind::Error;
    std::string lex(1, c);

    auto match = [&](char expected) -> bool {
        if (!at_end() && peek() == expected) {
            lex.push_back(advance());
            return true;
        }
        return false;
    };

    switch (c) {
    case '+':
        if (match('+')) kind = TokenKind::PlusPlus;
        else if (match('=')) kind = TokenKind::PlusAssign;
        else kind = TokenKind::Plus;
        break;
    case '-':
        if (match('-')) kind = TokenKind::MinusMinus;
        else if (match('=')) kind = TokenKind::MinusAssign;
        else kind = TokenKind::Minus;
        break;
    case '*':
        kind = match('=') ? TokenKind::StarAssign : TokenKind::Star;
        break;
    case '/':
        kind = match('=') ? TokenKind::SlashAssign : TokenKind::Slash;
        break;
    case '%':
        kind = match('=') ? TokenKind::PercentAssign : TokenKind::Percent;
        break;
    case '=':
        if (match('=')) kind = TokenKind::Eq;
        else if (match('>')) kind = TokenKind::FatArrow;
        else kind = TokenKind::Assign;
        break;
    case ':':
        kind = match('=') ? TokenKind::ColonAssign : TokenKind::Colon;
        break;
    case '!':
        kind = match('=') ? TokenKind::Neq : TokenKind::Bang;
        break;
    case '<':
        if (match('<')) kind = match('=') ? TokenKind::ShlAssign : TokenKind::Shl;
        else if (match('=')) kind = TokenKind::Le;
        else kind = TokenKind::Lt;
        break;
    case '>':
        if (match('>')) kind = match('=') ? TokenKind::ShrAssign : TokenKind::Shr;
        else if (match('=')) kind = TokenKind::Ge;
        else kind = TokenKind::Gt;
        break;
    case '&':
        if (match('&')) kind = TokenKind::AndAnd;
        else if (match('=')) kind = TokenKind::AmpAssign;
        else kind = TokenKind::Amp;
        break;
    case '|':
        if (match('|')) kind = TokenKind::OrOr;
        else if (match('=')) kind = TokenKind::PipeAssign;
        else kind = TokenKind::Pipe;
        break;
    case '^': kind = match('=') ? TokenKind::CaretAssign : TokenKind::Caret; break;
    case '(': kind = TokenKind::LParen; break;
    case ')': kind = TokenKind::RParen; break;
    case '{': kind = TokenKind::LBrace; break;
    case '}': kind = TokenKind::RBrace; break;
    case '[': kind = TokenKind::LBracket; break;
    case ']': kind = TokenKind::RBracket; break;
    case ',': kind = TokenKind::Comma; break;
    case '.':
        if (peek() == '.' && peek(1) == '.') {
            lex.push_back(advance());
            lex.push_back(advance());
            kind = TokenKind::Ellipsis;
        } else {
            kind = TokenKind::Dot;
        }
        break;
    case ';': kind = TokenKind::Semicolon; break;
    case '@': kind = TokenKind::At; break;
    default:
        diag_.report_error(start, std::format("unexpected character '{}'", c));
        break;
    }

    Token tok;
    tok.kind = kind;
    tok.span = SourceSpan{start, loc()};
    tok.lexeme = std::move(lex);
    return tok;
}

std::vector<Token> Lexer::tokenize() {
    std::vector<Token> tokens;
    bool insert_asi = false;

    while (true) {
        bool saw_newline = false;
        skip_spaces_and_comments(saw_newline);

        if (at_end()) {
            if (insert_asi) {
                SourceLoc end_loc = loc();
                tokens.push_back(Token{TokenKind::Semicolon, SourceSpan{end_loc, end_loc}, ";", 0, 0.0, {}, true});
            }
            SourceLoc end_loc = loc();
            tokens.push_back(Token{TokenKind::Eof, SourceSpan{end_loc, end_loc}, "", 0, 0.0, {}, false});
            break;
        }

        if (saw_newline && insert_asi) {
            // A bare map keyword can introduce a type or literal across a newline.
            const bool continues_map_type = tokens.back().kind == TokenKind::KwMap && peek() == '[' &&
                (tokens.size() < 2 || tokens[tokens.size() - 2].kind != TokenKind::Dot);
            if (!continues_map_type) {
                SourceLoc asi_loc = loc();
                tokens.push_back(Token{TokenKind::Semicolon, SourceSpan{asi_loc, asi_loc}, ";", 0, 0.0, {}, true});
            }
            insert_asi = false;
        }

        char c = peek();
        Token tok;
        if (is_ident_start(c)) {
            tok = lex_ident_or_keyword();
        } else if (std::isdigit(static_cast<unsigned char>(c)) != 0) {
            tok = lex_number();
        } else if (c == '"') {
            tok = lex_string();
        } else if (c == '\'') {
            tok = lex_char();
        } else {
            tok = lex_operator_or_punct();
        }

        insert_asi = triggers_asi(tok.kind);
        tokens.push_back(std::move(tok));
    }

    return tokens;
}

} // namespace baf_lang
