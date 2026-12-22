#include "parser/parser.hpp"

#include <utility>

namespace baf_lang {

std::vector<Param> Parser::parse_arrow_param_list() {
    std::vector<Param> params;
    if (!expect(TokenKind::LParen, "expected '('")) {
        return params;
    }
    mark(SyntaxRole::List);
    if (check(TokenKind::RParen)) {
        advance();
        return params;
    }

    struct PendingName {
        std::string name;
        SourceSpan span;
    };
    std::vector<PendingName> group;

    while (!at_end() && !check(TokenKind::RParen)) {
        if (!check(TokenKind::Ident)) {
            diag_.report_error(peek().span, "expected parameter name");
            return params;
        }
        Token name_tok = advance();
        group.push_back(PendingName{name_tok.lexeme, name_tok.span});

        if (can_start_type(peek().kind) || check(TokenKind::Ellipsis)) {
            const bool is_variadic = match(TokenKind::Ellipsis);
            if (is_variadic && group.size() > 1) {
                diag_.report_error(prev().span, "variadic parameter cannot share a type with multiple names");
            }
            auto type = parse_type();
            if (!type) {
                return params;
            }
            for (size_t i = 0; i < group.size(); ++i) {
                const bool last = i + 1 == group.size();
                std::unique_ptr<TypeExpr> ty_copy = last ? std::move(type) : clone_type_expr(type.get());
                params.push_back(Param{group[i].span, std::move(group[i].name), std::move(ty_copy), is_variadic && last});
            }
            group.clear();
            if (!match(TokenKind::Comma)) {
                break;
            }
            if (check(TokenKind::RParen)) {
                break;
            }
            if (is_variadic) {
                diag_.report_error(prev().span, "variadic parameter must be the last parameter");
            }
        } else if (match(TokenKind::Comma)) {
            if (check(TokenKind::RParen)) {
                break;
            }
        } else {
            break;
        }
    }

    for (auto& p : group) {
        params.push_back(Param{p.span, std::move(p.name), nullptr, false});
    }

    expect(TokenKind::RParen, "expected ')' after closure parameter list");
    return params;
}

std::unique_ptr<Expr> Parser::parse_arrow_closure() {
    SourceLoc start = peek().span.start;
    std::vector<Param> params;
    std::unique_ptr<TypeExpr> ret_ty;

    if (check(TokenKind::Ident) && peek(1).kind == TokenKind::FatArrow) {
        Token name_tok = advance();
        params.push_back(Param{name_tok.span, name_tok.lexeme, nullptr, false});
        advance(); // '=>'
    } else {
        params = parse_arrow_param_list();
        if (diag_.has_errors()) {
            return nullptr;
        }
        if (!check(TokenKind::FatArrow) && !at_end()) {
            ret_ty = parse_return_types();
            if (!ret_ty && diag_.has_errors()) {
                return nullptr;
            }
        }
        if (!expect(TokenKind::FatArrow, "expected '=>' in closure literal")) {
            return nullptr;
        }
    }

    SourceSpan arrow_span = prev().span;
    std::unique_ptr<BlockStmt> body;
    std::unique_ptr<Expr> body_expr;
    if (check(TokenKind::LBrace)) {
        bool saved_allow = allow_struct_lit_;
        allow_struct_lit_ = true;
        body = parse_block();
        allow_struct_lit_ = saved_allow;
        if (!body) {
            return nullptr;
        }
    } else {
        body_expr = parse_expr();
        if (!body_expr) {
            return nullptr;
        }
    }

    return std::make_unique<Expr>(Expr{
        SourceSpan{start, prev().span.end},
        FuncLitExpr{std::move(params), std::move(ret_ty), std::move(body), std::move(body_expr), arrow_span},
    });
}

std::unique_ptr<Expr> Parser::parse_struct_lit(std::string pkg_alias, std::string name,
                                               std::vector<std::unique_ptr<TypeExpr>> type_args, SourceLoc start) {
    expect(TokenKind::LBrace, "expected '{'");
    mark(name.empty() ? SyntaxRole::Literal : SyntaxRole::AttachedLiteral);
    std::vector<StructLitField> fields;
    bool saved_allow = allow_struct_lit_;
    allow_struct_lit_ = true;

    bool saw_named = false;
    bool saw_positional = false;

    while (!at_end() && !check(TokenKind::RBrace)) {
        SourceLoc f_start = peek().span.start;
        std::optional<std::string> fname;
        if (check(TokenKind::Ident) && peek(1).kind == TokenKind::Colon) {
            fname = advance().lexeme;
            advance(); // ':'
            saw_named = true;
        } else {
            saw_positional = true;
        }
        auto val = parse_expr();
        if (!val) {
            allow_struct_lit_ = saved_allow;
            return nullptr;
        }
        fields.push_back(StructLitField{SourceSpan{f_start, val->span.end}, std::move(fname), std::move(val)});
        if (!match(TokenKind::Comma)) {
            break;
        }
    }

    allow_struct_lit_ = saved_allow;
    if (saw_named && saw_positional) {
        diag_.report_error(SourceSpan{start, prev().span.end},
                           "cannot mix named and positional fields in struct literal");
    }
    if (!expect(TokenKind::RBrace, "expected '}' closing struct literal")) {
        return nullptr;
    }
    return std::make_unique<Expr>(Expr{
        SourceSpan{start, prev().span.end},
        StructLitExpr{std::move(pkg_alias), std::move(name), std::move(type_args), std::move(fields)},
    });
}

std::unique_ptr<Expr> Parser::parse_slice_lit(std::unique_ptr<TypeExpr> elem_type, SourceLoc start) {
    if (!expect(TokenKind::LBrace, "expected '{' in slice literal")) {
        return nullptr;
    }
    mark(SyntaxRole::AttachedLiteral);
    std::vector<std::unique_ptr<Expr>> elems;
    bool saved_allow = allow_struct_lit_;
    allow_struct_lit_ = true;

    while (!at_end() && !check(TokenKind::RBrace)) {
        auto val = parse_expr();
        if (!val) {
            allow_struct_lit_ = saved_allow;
            return nullptr;
        }
        elems.push_back(std::move(val));
        if (!match(TokenKind::Comma)) {
            break;
        }
    }

    allow_struct_lit_ = saved_allow;
    if (!expect(TokenKind::RBrace, "expected '}' closing slice literal")) {
        return nullptr;
    }
    return std::make_unique<Expr>(Expr{
        SourceSpan{start, prev().span.end},
        SliceLitExpr{std::move(elem_type), std::move(elems)},
    });
}

std::unique_ptr<Expr> Parser::parse_array_lit(std::unique_ptr<TypeExpr> type, SourceLoc start) {
    if (!check(TokenKind::LBrace)) {
        diag_.report_error(peek().span, "expected '{' in array literal");
        return nullptr;
    }
    auto lit = parse_slice_lit(nullptr, start);
    if (!lit) return nullptr;
    auto& elems = std::get<SliceLitExpr>(lit->node).elems;
    return std::make_unique<Expr>(Expr{lit->span, ArrayLitExpr{std::move(type), std::move(elems)}});
}

std::unique_ptr<Expr> Parser::parse_map_lit(std::unique_ptr<TypeExpr> key_type,
                                            std::unique_ptr<TypeExpr> val_type,
                                            SourceLoc start) {
    if (!expect(TokenKind::LBrace, "expected '{' in map literal")) {
        return nullptr;
    }
    mark(SyntaxRole::AttachedLiteral);
    std::vector<MapLitEntry> entries;
    bool saved_allow = allow_struct_lit_;
    allow_struct_lit_ = true;

    while (!at_end() && !check(TokenKind::RBrace)) {
        SourceLoc e_start = peek().span.start;
        auto k = parse_expr();
        if (!k) {
            allow_struct_lit_ = saved_allow;
            return nullptr;
        }
        if (!expect(TokenKind::Colon, "expected ':' after map literal key")) {
            allow_struct_lit_ = saved_allow;
            return nullptr;
        }
        auto v = parse_expr();
        if (!v) {
            allow_struct_lit_ = saved_allow;
            return nullptr;
        }
        entries.push_back(MapLitEntry{SourceSpan{e_start, v->span.end}, std::move(k), std::move(v)});
        if (!match(TokenKind::Comma)) {
            break;
        }
    }

    allow_struct_lit_ = saved_allow;
    if (!expect(TokenKind::RBrace, "expected '}' closing map literal")) {
        return nullptr;
    }
    return std::make_unique<Expr>(Expr{
        SourceSpan{start, prev().span.end},
        MapLitExpr{std::move(key_type), std::move(val_type), std::move(entries)},
    });
}

} // namespace baf_lang
