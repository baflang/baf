#include "parser/parser.hpp"

#include <format>
#include <utility>

namespace baf_lang {

int Parser::binary_precedence(TokenKind k) noexcept {
    switch (k) {
    case TokenKind::OrOr: return 1;
    case TokenKind::AndAnd: return 2;
    case TokenKind::Eq:
    case TokenKind::Neq:
    case TokenKind::Lt:
    case TokenKind::Le:
    case TokenKind::Gt:
    case TokenKind::Ge: return 3;
    case TokenKind::Plus:
    case TokenKind::Minus:
    case TokenKind::Pipe:
    case TokenKind::Caret: return 4;
    case TokenKind::Star:
    case TokenKind::Slash:
    case TokenKind::Percent:
    case TokenKind::Shl:
    case TokenKind::Shr:
    case TokenKind::Amp: return 5;
    case TokenKind::KwCatch:
    case TokenKind::KwOr: return 6;
    default: return 0;
    }
}

std::unique_ptr<Expr> Parser::parse_expr(int min_prec) {
    if (min_prec == 1 &&
        ((check(TokenKind::Ident) && peek(1).kind == TokenKind::FatArrow) ||
         (check(TokenKind::LParen) && looks_like_arrow_closure()))) {
        return parse_arrow_closure();
    }

    auto lhs = parse_unary();
    if (!lhs) return nullptr;

    while (true) {
        int prec = binary_precedence(peek().kind);
        if (prec < min_prec) {
            break;
        }
        if (peek().kind == TokenKind::KwCatch) {
            advance();
            std::string binding;
            SourceSpan binding_span{};
            if (check(TokenKind::Ident)) {
                const Token& name = advance();
                binding = name.lexeme;
                binding_span = name.span;
            }
            if (!check(TokenKind::LBrace)) {
                diag_.report_error(peek().span, "expected '{' or error binding name followed by '{' after 'catch'");
                return nullptr;
            }
            auto blk = parse_block();
            if (!blk) return nullptr;
            SourceSpan span{lhs->span.start, blk->span.end};
            lhs = std::make_unique<Expr>(Expr{
                span,
                CatchExpr{std::move(lhs), std::move(blk), std::move(binding), binding_span},
            });
            continue;
        }
        if (peek().kind == TokenKind::KwOr) {
            advance();
            if (check(TokenKind::LBrace)) {
                auto blk = parse_block();
                if (!blk) return nullptr;
                SourceSpan span{lhs->span.start, blk->span.end};
                lhs = std::make_unique<Expr>(Expr{
                    span,
                    OrExpr{std::move(lhs), nullptr, std::move(blk)},
                });
                continue;
            }
            auto rhs = parse_expr(prec);
            if (!rhs) return nullptr;
            SourceSpan span{lhs->span.start, rhs->span.end};
            lhs = std::make_unique<Expr>(Expr{
                span,
                OrExpr{std::move(lhs), std::move(rhs), nullptr},
            });
            continue;
        }
        TokenKind op = advance().kind;
        auto rhs = parse_expr(prec + 1);
        if (!rhs) return nullptr;
        SourceSpan span{lhs->span.start, rhs->span.end};
        lhs = std::make_unique<Expr>(Expr{span, BinaryExpr{op, std::move(lhs), std::move(rhs)}});
    }
    return lhs;
}

std::unique_ptr<Expr> Parser::parse_unary() {
    if (check(TokenKind::KwTry)) {
        Token op = advance();
        auto operand = parse_unary();
        if (!operand) return nullptr;
        SourceSpan span{op.span.start, operand->span.end};
        return std::make_unique<Expr>(Expr{span, TryExpr{std::move(operand)}});
    }
    if (check(TokenKind::Minus) || check(TokenKind::Bang) ||
        check(TokenKind::Star) || check(TokenKind::Amp) || check(TokenKind::Plus)) {
        Token op = advance();
        mark(SyntaxRole::Prefix);
        auto operand = parse_unary();
        if (!operand) return nullptr;
        SourceSpan span{op.span.start, operand->span.end};
        return std::make_unique<Expr>(Expr{span, UnaryExpr{op.kind, std::move(operand)}});
    }
    return parse_postfix();
}

std::unique_ptr<Expr> Parser::parse_postfix() {
    auto expr = parse_primary();
    if (!expr) return nullptr;

    while (true) {
        if (match(TokenKind::LParen)) {
            mark(SyntaxRole::AttachedList);
            std::vector<std::unique_ptr<Expr>> args;
            bool spread = false;
            bool saved_allow = allow_struct_lit_;
            allow_struct_lit_ = true;
            if (!check(TokenKind::RParen)) {
                do {
                    if (spread) {
                        diag_.report_error(peek().span, "only the last argument can be spread with '...'");
                    }
                    spread = match(TokenKind::Ellipsis) || spread;
                    auto arg = parse_expr();
                    if (!arg) {
                        allow_struct_lit_ = saved_allow;
                        return nullptr;
                    }
                    if (check(TokenKind::Ellipsis)) {
                        diag_.report_error(peek().span, "write '...' before the argument to spread it, as in 'f(...xs)'");
                        advance();
                    }
                    args.push_back(std::move(arg));
                } while (match(TokenKind::Comma) && !check(TokenKind::RParen));
            }
            allow_struct_lit_ = saved_allow;
            if (!expect(TokenKind::RParen, "expected ')' after arguments")) {
                return nullptr;
            }
            SourceSpan span{expr->span.start, prev().span.end};
            CallExpr call{std::move(expr), std::move(args)};
            call.spread = spread;
            expr = std::make_unique<Expr>(Expr{span, std::move(call)});
        } else if (match(TokenKind::LBracket)) {
            mark(SyntaxRole::IndexBracket);
            bool saved_allow = allow_struct_lit_;
            allow_struct_lit_ = true;
            if (match(TokenKind::Colon)) {
                mark(SyntaxRole::SliceColon);
                std::unique_ptr<Expr> high;
                if (!check(TokenKind::RBracket)) {
                    high = parse_expr();
                    if (!high) {
                        allow_struct_lit_ = saved_allow;
                        return nullptr;
                    }
                }
                allow_struct_lit_ = saved_allow;
                if (!expect(TokenKind::RBracket, "expected ']' closing slice expression")) {
                    return nullptr;
                }
                SourceSpan span{expr->span.start, prev().span.end};
                expr = std::make_unique<Expr>(Expr{span, SliceExpr{std::move(expr), nullptr, std::move(high)}});
            } else {
                auto first = parse_expr();
                if (!first) {
                    allow_struct_lit_ = saved_allow;
                    return nullptr;
                }
                if (match(TokenKind::Colon)) {
                    mark(SyntaxRole::SliceColon);
                    std::unique_ptr<Expr> high;
                    if (!check(TokenKind::RBracket)) {
                        high = parse_expr();
                        if (!high) {
                            allow_struct_lit_ = saved_allow;
                            return nullptr;
                        }
                    }
                    allow_struct_lit_ = saved_allow;
                    if (!expect(TokenKind::RBracket, "expected ']' closing slice expression")) {
                        return nullptr;
                    }
                    SourceSpan span{expr->span.start, prev().span.end};
                    expr = std::make_unique<Expr>(
                        Expr{span, SliceExpr{std::move(expr), std::move(first), std::move(high)}});
                } else {
                    allow_struct_lit_ = saved_allow;
                    if (!expect(TokenKind::RBracket, "expected ']' closing index expression")) {
                        return nullptr;
                    }
                    SourceSpan span{expr->span.start, prev().span.end};
                    expr = std::make_unique<Expr>(Expr{span, IndexExpr{std::move(expr), std::move(first)}});
                }
            }
        } else if (match(TokenKind::Dot)) {
            if (!check(TokenKind::Ident) && !check(TokenKind::KwAttr) && !check(TokenKind::KwMap)) {
                diag_.report_error(peek().span, "expected field or method name after '.'");
                return nullptr;
            }
            Token field = advance();
            SourceSpan span{expr->span.start, field.span.end};
            expr = std::make_unique<Expr>(Expr{span, FieldExpr{std::move(expr), field.lexeme}});
        } else if (check(TokenKind::Lt) &&
                   (std::holds_alternative<IdentExpr>(expr->node) || std::holds_alternative<FieldExpr>(expr->node)) &&
                   looks_like_generic_args()) {
            SourceLoc start = expr->span.start;
            auto type_args = parse_type_arg_list();
            if (diag_.has_errors() && type_args.empty()) {
                return nullptr;
            }
            if (allow_struct_lit_ && check(TokenKind::LBrace)) {
                if (auto* id = std::get_if<IdentExpr>(&expr->node)) {
                    std::string name = id->name;
                    expr = parse_struct_lit("", std::move(name), std::move(type_args), start);
                    if (!expr) return nullptr;
                } else if (auto* fe = std::get_if<FieldExpr>(&expr->node)) {
                    if (auto* base_id = std::get_if<IdentExpr>(&fe->base->node)) {
                        std::string pkg = base_id->name;
                        std::string name = fe->field;
                        expr = parse_struct_lit(std::move(pkg), std::move(name), std::move(type_args), start);
                        if (!expr) return nullptr;
                    } else {
                        diag_.report_error(expr->span, "expected struct type before '{'");
                        return nullptr;
                    }
                }
            } else {
                SourceSpan span{start, prev().span.end};
                expr = std::make_unique<Expr>(Expr{span, GenericInstExpr{std::move(expr), std::move(type_args)}});
            }
        } else if (allow_struct_lit_ && check(TokenKind::LBrace)) {
            if (auto* id = std::get_if<IdentExpr>(&expr->node)) {
                std::string name = id->name;
                SourceLoc start = expr->span.start;
                expr = parse_struct_lit("", std::move(name), {}, start);
                if (!expr) return nullptr;
            } else if (auto* fe = std::get_if<FieldExpr>(&expr->node)) {
                if (auto* base_id = std::get_if<IdentExpr>(&fe->base->node)) {
                    std::string pkg = base_id->name;
                    std::string name = fe->field;
                    SourceLoc start = expr->span.start;
                    expr = parse_struct_lit(std::move(pkg), std::move(name), {}, start);
                    if (!expr) return nullptr;
                } else {
                    break;
                }
            } else {
                break;
            }
        } else {
            break;
        }
    }
    return expr;
}

std::unique_ptr<Expr> Parser::parse_primary() {
    const Token& t = peek();
    switch (t.kind) {
    case TokenKind::IntLit:
        advance();
        return std::make_unique<Expr>(Expr{t.span, IntLitExpr{t.int_val, false}});
    case TokenKind::CharLit:
        advance();
        return std::make_unique<Expr>(Expr{t.span, IntLitExpr{t.int_val, true}});
    case TokenKind::FloatLit:
        advance();
        return std::make_unique<Expr>(Expr{t.span, FloatLitExpr{t.float_val}});
    case TokenKind::StringLit:
        advance();
        return std::make_unique<Expr>(Expr{t.span, StringLitExpr{t.str_val}});
    case TokenKind::KwTrue:
        advance();
        return std::make_unique<Expr>(Expr{t.span, BoolLitExpr{true}});
    case TokenKind::KwFalse:
        advance();
        return std::make_unique<Expr>(Expr{t.span, BoolLitExpr{false}});
    case TokenKind::KwNil:
        advance();
        return std::make_unique<Expr>(Expr{t.span, NilExpr{}});
    case TokenKind::Dot: {
        // `.name`: an enum variant typed by its context.
        if (peek(1).kind != TokenKind::Ident) break;
        SourceLoc start = t.span.start;
        advance();
        mark(SyntaxRole::VariantDot);
        const Token& name = advance();
        return std::make_unique<Expr>(Expr{SourceSpan{start, name.span.end}, DotIdentExpr{name.lexeme}});
    }
    case TokenKind::KwFn:
        diag_.report_error(t.span, "function literals use '=>' syntax (e.g. 'x => expr' or '(x T) => { ... }')");
        return nullptr;
    case TokenKind::LBracket: {
        SourceLoc start = t.span.start;
        auto lit_ty = parse_type();
        if (!lit_ty) return nullptr;
        if (std::holds_alternative<ArrayTypeExpr>(lit_ty->node)) {
            return parse_array_lit(std::move(lit_ty), start);
        }
        auto elem_ty = std::move(std::get<SliceTypeExpr>(lit_ty->node).elem);
        if (match(TokenKind::LParen)) {
            mark(SyntaxRole::AttachedParen);
            bool saved_allow = allow_struct_lit_;
            allow_struct_lit_ = true;
            auto arg = parse_expr();
            allow_struct_lit_ = saved_allow;
            if (!arg) return nullptr;
            if (!expect(TokenKind::RParen, "expected ')' after slice conversion argument")) {
                return nullptr;
            }
            return std::make_unique<Expr>(
                Expr{SourceSpan{start, prev().span.end}, SliceConvExpr{std::move(elem_ty), std::move(arg)}});
        }
        return parse_slice_lit(std::move(elem_ty), start);
    }
    case TokenKind::KwMap: {
        if (peek(1).kind != TokenKind::LBracket) {
            advance();
            return std::make_unique<Expr>(Expr{t.span, IdentExpr{t.lexeme}});
        }
        SourceLoc start = advance().span.start;
        if (!expect(TokenKind::LBracket, "expected '[' after 'map'")) {
            return nullptr;
        }
        auto key_ty = parse_type();
        if (!key_ty) return nullptr;
        if (!expect(TokenKind::RBracket, "expected ']' after map key type")) {
            return nullptr;
        }
        mark(SyntaxRole::TypeBracketClose);
        auto val_ty = parse_type();
        if (!val_ty) return nullptr;
        return parse_map_lit(std::move(key_ty), std::move(val_ty), start);
    }
    case TokenKind::Ident: {
        if (t.lexeme == "new" && peek(1).kind == TokenKind::LParen) {
            SourceLoc start = advance().span.start;
            advance(); // '('
            mark(SyntaxRole::AttachedList);
            auto ty = parse_type();
            if (!ty) return nullptr;
            match(TokenKind::Comma);
            if (!expect(TokenKind::RParen, "expected ')' after type in new(...)")) {
                return nullptr;
            }
            return std::make_unique<Expr>(Expr{SourceSpan{start, prev().span.end}, NewExpr{std::move(ty)}});
        }
        if (t.lexeme == "make" && peek(1).kind == TokenKind::LParen) {
            SourceLoc start = advance().span.start;
            advance(); // '('
            mark(SyntaxRole::AttachedList);
            auto ty = parse_type();
            if (!ty) return nullptr;
            std::vector<std::unique_ptr<Expr>> args;
            bool saved_allow = allow_struct_lit_;
            allow_struct_lit_ = true;
            while (match(TokenKind::Comma) && !check(TokenKind::RParen)) {
                auto arg = parse_expr();
                if (!arg) {
                    allow_struct_lit_ = saved_allow;
                    return nullptr;
                }
                args.push_back(std::move(arg));
            }
            allow_struct_lit_ = saved_allow;
            if (!expect(TokenKind::RParen, "expected ')' after make(...)")) {
                return nullptr;
            }
            return std::make_unique<Expr>(
                Expr{SourceSpan{start, prev().span.end}, MakeExpr{std::move(ty), std::move(args)}});
        }
        advance();
        return std::make_unique<Expr>(Expr{t.span, IdentExpr{t.lexeme}});
    }
    case TokenKind::LParen: {
        advance();
        bool saved_allow = allow_struct_lit_;
        allow_struct_lit_ = true;
        auto inner = parse_expr();
        allow_struct_lit_ = saved_allow;
        if (!inner) return nullptr;
        expect(TokenKind::RParen, "expected ')'");
        return inner;
    }
    case TokenKind::LBrace:
        // `{...}` with no type name: a struct literal typed by its context. Where a
        // block may follow (an `if`, `for` or `switch` header) `{` opens that block.
        if (allow_struct_lit_) {
            return parse_struct_lit("", "", {}, t.span.start);
        }
        [[fallthrough]];
    default:
        diag_.report_error(t.span,
                           std::format("expected expression, got '{}'",
                                       t.lexeme.empty() ? std::string(token_kind_name(t.kind)) : t.lexeme));
        return nullptr;
    }
}

} // namespace baf_lang
