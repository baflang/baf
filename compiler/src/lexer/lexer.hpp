#pragma once

#include "diag/diagnostic.hpp"
#include "lexer/token.hpp"

#include <string_view>
#include <vector>

namespace baf_lang {

class Lexer {
public:
    Lexer(std::string_view source, DiagnosticEngine& diag,
          std::vector<SourceSpan>* comments = nullptr);

    [[nodiscard]] std::vector<Token> tokenize();
    [[nodiscard]] static bool is_identifier(std::string_view text) noexcept;

private:
    char peek(size_t ahead = 0) const noexcept;
    char advance() noexcept;
    bool at_end() const noexcept;
    SourceLoc loc() const noexcept;

    void skip_spaces_and_comments(bool& saw_newline);
    Token lex_ident_or_keyword();
    Token lex_number();
    Token lex_string();
    Token lex_char();
    Token lex_operator_or_punct();

    static bool triggers_asi(TokenKind k) noexcept;

    std::string_view src_;
    DiagnosticEngine& diag_;
    std::vector<SourceSpan>* comments_;
    size_t pos_ = 0;
    uint32_t line_ = 1;
    uint32_t col_ = 1;
};

} // namespace baf_lang
