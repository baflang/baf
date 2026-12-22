#include "parser/parser.hpp"
#include "ast/ast_clone.hpp"

#include <utility>

namespace baf_lang {

std::unique_ptr<TypeExpr> Parser::clone_type_expr(const TypeExpr* t) {
    return baf_lang::clone_type_expr(t);
}

std::vector<std::unique_ptr<TypeExpr>> Parser::parse_type_arg_list() {
    std::vector<std::unique_ptr<TypeExpr>> args;
    if (!expect(TokenKind::Lt, "expected '<' starting type argument list")) {
        return args;
    }
    mark(SyntaxRole::GenericList);
    while (!at_end() && !check_gt()) {
        auto ty = parse_type();
        if (!ty) return args;
        args.push_back(std::move(ty));
        if (check_gt() || !match(TokenKind::Comma)) {
            break;
        }
    }
    if (args.empty()) {
        diag_.report_error(peek().span, "expected at least one type argument");
    }
    expect_gt("expected '>' closing type argument list");
    return args;
}

bool Parser::can_start_type(TokenKind k) noexcept {
    switch (k) {
    case TokenKind::Ident:
    case TokenKind::Star:
    case TokenKind::LBracket:
    case TokenKind::KwMap:
    case TokenKind::KwFn:
        return true;
    default:
        return false;
    }
}

std::unique_ptr<TypeExpr> Parser::parse_return_types() {
    if (match(TokenKind::LParen)) {
        mark(SyntaxRole::List);
        SourceLoc start = prev().span.start;
        if (match(TokenKind::RParen)) {
            diag_.report_error(SourceSpan{start, prev().span.end},
                               "empty return type list '()' is not allowed (use 'void')");
            return nullptr;
        }
        std::vector<std::unique_ptr<TypeExpr>> elems;
        do {
            auto ty = parse_type();
            if (!ty) return nullptr;
            elems.push_back(std::move(ty));
        } while (match(TokenKind::Comma) && !check(TokenKind::RParen));
        if (!expect(TokenKind::RParen, "expected ')' closing return type list")) {
            return nullptr;
        }
        if (elems.size() == 1) {
            return std::move(elems[0]);
        }
        return std::make_unique<TypeExpr>(
            TypeExpr{SourceSpan{start, prev().span.end}, TupleTypeExpr{std::move(elems)}});
    }
    if (can_start_type(peek().kind)) {
        return parse_type();
    }
    return nullptr;
}

// Parses the length between the brackets of an array type.
std::shared_ptr<Expr> Parser::parse_array_len() {
    if (check(TokenKind::Ellipsis)) {
        diag_.report_error(peek().span, "array length '...' is not supported yet; write the length");
        return nullptr;
    }
    bool saved_allow = allow_struct_lit_;
    allow_struct_lit_ = true;
    auto len = parse_expr();
    allow_struct_lit_ = saved_allow;
    return len;
}

std::unique_ptr<TypeExpr> Parser::parse_type() {
    SourceLoc start = peek().span.start;
    if (match(TokenKind::Star)) {
        mark(SyntaxRole::Prefix);
        auto elem = parse_type();
        if (!elem) return nullptr;
        SourceSpan span{start, elem->span.end};
        return std::make_unique<TypeExpr>(TypeExpr{span, PointerTypeExpr{std::move(elem)}});
    }
    if (match(TokenKind::LBracket)) {
        std::shared_ptr<Expr> len;
        if (!check(TokenKind::RBracket)) {
            len = parse_array_len();
            if (!len) return nullptr;
        }
        if (!expect(TokenKind::RBracket, len ? "expected ']' after array length" : "expected ']' in slice type")) {
            return nullptr;
        }
        mark(SyntaxRole::TypeBracketClose);
        auto elem = parse_type();
        if (!elem) return nullptr;
        SourceSpan span{start, elem->span.end};
        if (len) {
            return std::make_unique<TypeExpr>(TypeExpr{span, ArrayTypeExpr{std::move(len), std::move(elem)}});
        }
        return std::make_unique<TypeExpr>(TypeExpr{span, SliceTypeExpr{std::move(elem)}});
    }
    if (match(TokenKind::KwMap)) {
        if (!expect(TokenKind::LBracket, "expected '[' after 'map'")) {
            return nullptr;
        }
        auto key = parse_type();
        if (!key) return nullptr;
        if (!expect(TokenKind::RBracket, "expected ']' after map key type")) {
            return nullptr;
        }
        mark(SyntaxRole::TypeBracketClose);
        auto val = parse_type();
        if (!val) return nullptr;
        SourceSpan span{start, val->span.end};
        return std::make_unique<TypeExpr>(TypeExpr{span, MapTypeExpr{std::move(key), std::move(val)}});
    }
    if (match(TokenKind::KwFn)) {
        if (!expect(TokenKind::LParen, "expected '(' in function type")) {
            return nullptr;
        }
        mark(SyntaxRole::AttachedList);
        std::vector<std::unique_ptr<TypeExpr>> params;
        bool is_variadic = false;
        while (!at_end() && !check(TokenKind::RParen)) {
            if (is_variadic) {
                diag_.report_error(peek().span, "variadic parameter must be the last parameter");
            }
            size_t k = 0;
            size_t name_count = 0;
            bool is_named = false;
            if (peek(0).kind == TokenKind::Ident) {
                k = 1;
                name_count = 1;
                while (peek(k).kind == TokenKind::Comma && peek(k + 1).kind == TokenKind::Ident) {
                    k += 2;
                    ++name_count;
                }
                if (can_start_type(peek(k).kind) || peek(k).kind == TokenKind::Ellipsis) {
                    is_named = true;
                }
            }
            if (is_named) {
                for (size_t i = 0; i < k; ++i) {
                    advance();
                }
                if (match(TokenKind::Ellipsis)) {
                    is_variadic = true;
                    if (name_count > 1) {
                        diag_.report_error(prev().span, "variadic parameter cannot share a type with multiple names");
                    }
                }
                auto pty = parse_type();
                if (!pty) return nullptr;
                for (size_t i = 0; i < name_count; ++i) {
                    params.push_back((i + 1 == name_count) ? std::move(pty) : clone_type_expr(pty.get()));
                }
            } else {
                is_variadic = match(TokenKind::Ellipsis) || is_variadic;
                auto pty = parse_type();
                if (!pty) return nullptr;
                params.push_back(std::move(pty));
            }
            if (!match(TokenKind::Comma)) {
                break;
            }
        }
        if (!expect(TokenKind::RParen, "expected ')' closing function type parameters")) {
            return nullptr;
        }
        if (!check(TokenKind::LParen) && !can_start_type(peek().kind)) {
            diag_.report_error(peek().span,
                               "expected return type in function type (use 'void' for no return value)");
            return nullptr;
        }
        std::unique_ptr<TypeExpr> ret_ty = parse_return_types();
        if (!ret_ty) {
            if (!diag_.has_errors()) {
                diag_.report_error(peek().span,
                                   "expected return type in function type (use 'void' for no return value)");
            }
            return nullptr;
        }
        SourceLoc end_loc = ret_ty ? ret_ty->span.end : prev().span.end;
        return std::make_unique<TypeExpr>(
            TypeExpr{SourceSpan{start, end_loc}, FuncTypeExpr{std::move(params), std::move(ret_ty), is_variadic}});
    }
    if (check(TokenKind::Ident)) {
        Token first = advance();
        if (match(TokenKind::Dot)) {
            if (!check(TokenKind::Ident)) {
                diag_.report_error(peek().span, "expected type name after '.'");
                return nullptr;
            }
            Token second = advance();
            std::vector<std::unique_ptr<TypeExpr>> type_args;
            if (check(TokenKind::Lt)) {
                type_args = parse_type_arg_list();
            }
            return std::make_unique<TypeExpr>(TypeExpr{
                SourceSpan{start, prev().span.end},
                NamedTypeExpr{first.lexeme, second.lexeme, std::move(type_args)},
            });
        }
        std::vector<std::unique_ptr<TypeExpr>> type_args;
        if (check(TokenKind::Lt)) {
            type_args = parse_type_arg_list();
        }
        return std::make_unique<TypeExpr>(TypeExpr{
            SourceSpan{start, prev().span.end},
            NamedTypeExpr{"", first.lexeme, std::move(type_args)},
        });
    }
    diag_.report_error(peek().span, "expected type name");
    return nullptr;
}

} // namespace baf_lang
