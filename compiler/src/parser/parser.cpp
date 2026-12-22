#include "parser/parser.hpp"

#include <format>
#include <utility>

namespace baf_lang {

Parser::Parser(std::span<const Token> tokens, DiagnosticEngine& diag, std::span<SyntaxRole> syntax)
    : tokens_(tokens), diag_(diag), syntax_(syntax) {}

void Parser::mark(SyntaxRole role) noexcept {
    if (!syntax_.empty()) {
        syntax_[pos_ - 1] = role;
    }
}

const Token& Parser::peek(size_t ahead) const noexcept {
    if (pos_ + ahead >= tokens_.size()) {
        return tokens_.back();
    }
    return tokens_[pos_ + ahead];
}

const Token& Parser::prev() const noexcept {
    if (pos_ == 0) {
        return tokens_.front();
    }
    return tokens_[pos_ - 1];
}

bool Parser::check(TokenKind k) const noexcept {
    return peek().kind == k;
}

bool Parser::match(TokenKind k) noexcept {
    if (check(k)) {
        advance();
        return true;
    }
    return false;
}

bool Parser::at_end() const noexcept {
    return peek().kind == TokenKind::Eof;
}

const Token& Parser::advance() noexcept {
    if (!at_end()) {
        ++pos_;
    }
    return prev();
}

bool Parser::expect(TokenKind k, std::string_view msg) {
    if (check(k)) {
        advance();
        return true;
    }
    diag_.report_error(peek().span,
                       std::format("{}; got '{}'", msg,
                                   peek().lexeme.empty() ? std::string(token_kind_name(peek().kind)) : peek().lexeme));
    return false;
}

bool Parser::check_gt() const noexcept {
    return pending_gt_ > 0 || check(TokenKind::Gt) || check(TokenKind::Shr);
}

bool Parser::match_gt() noexcept {
    if (pending_gt_ > 0) {
        --pending_gt_;
        return true;
    }
    if (match(TokenKind::Gt)) {
        mark(SyntaxRole::GenericClose);
        return true;
    }
    if (match(TokenKind::Shr)) {
        mark(SyntaxRole::GenericClose);
        pending_gt_ = 1;
        return true;
    }
    return false;
}

bool Parser::expect_gt(std::string_view msg) {
    if (match_gt()) {
        return true;
    }
    diag_.report_error(peek().span,
                       std::format("{}; got '{}'", msg,
                                   peek().lexeme.empty() ? std::string(token_kind_name(peek().kind)) : peek().lexeme));
    return false;
}

void Parser::consume_semicolons() noexcept {
    while (match(TokenKind::Semicolon)) {
    }
}

bool Parser::expect_semicolon_or_rbrace() {
    if (check(TokenKind::Semicolon)) {
        consume_semicolons();
        return true;
    }
    if (check(TokenKind::RBrace) || at_end()) {
        return true;
    }
    diag_.report_error(peek().span, "expected ';' or newline after statement");
    return false;
}

void Parser::synchronize_decl() noexcept {
    pending_gt_ = 0;
    while (!at_end()) {
        if (check(TokenKind::Semicolon)) {
            consume_semicolons();
            return;
        }
        switch (peek().kind) {
        case TokenKind::KwPub:
        case TokenKind::KwExtern:
        case TokenKind::KwIntrinsic:
        case TokenKind::KwFn:
        case TokenKind::KwType:
        case TokenKind::KwVar:
        case TokenKind::KwConst:
            return;
        default:
            advance();
            break;
        }
    }
}

std::expected<File, std::string> Parser::parse_file() {
    File file;
    consume_semicolons();

    while (match(TokenKind::KwImport)) {
        parse_import_decl(file.imports);
        consume_semicolons();
    }

    while (!at_end()) {
        if (auto decl = parse_top_decl()) {
            file.decls.push_back(std::move(*decl));
        } else {
            synchronize_decl();
        }
        consume_semicolons();
    }

    if (diag_.has_errors()) {
        return std::unexpected("parse failed");
    }
    return file;
}

} // namespace baf_lang
