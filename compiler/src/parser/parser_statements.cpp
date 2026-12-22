#include "parser/parser.hpp"

#include <format>
#include <utility>

namespace baf_lang {

std::unique_ptr<BlockStmt> Parser::parse_block() {
    SourceLoc start = peek().span.start;
    if (!expect(TokenKind::LBrace, "expected '{'")) {
        return nullptr;
    }
    mark(SyntaxRole::Block);
    bool saved_allow = allow_struct_lit_;
    allow_struct_lit_ = true;
    auto block = std::make_unique<BlockStmt>();
    consume_semicolons();

    while (!at_end() && !check(TokenKind::RBrace)) {
        auto stmt = parse_stmt();
        if (stmt) {
            block->stmts.push_back(std::move(stmt));
        } else {
            while (!at_end() && !check(TokenKind::Semicolon) && !check(TokenKind::RBrace)) {
                advance();
            }
        }
        consume_semicolons();
    }

    allow_struct_lit_ = saved_allow;
    expect(TokenKind::RBrace, "expected '}'");
    block->span = SourceSpan{start, prev().span.end};
    return block;
}

std::unique_ptr<Stmt> Parser::parse_stmt() {
    SourceLoc start = peek().span.start;

    if (check(TokenKind::LBrace)) {
        auto blk = parse_block();
        if (!blk) return nullptr;
        expect_semicolon_or_rbrace();
        SourceSpan sp = blk->span;
        return std::make_unique<Stmt>(Stmt{sp, std::move(blk)});
    }

    if (match(TokenKind::KwVar)) {
        if (!check(TokenKind::Ident)) {
            diag_.report_error(peek().span, "expected variable name");
            return nullptr;
        }
        const Token& name = advance();
        std::unique_ptr<TypeExpr> ty;
        std::unique_ptr<Expr> init;
        if (!check(TokenKind::Assign)) {
            ty = parse_type();
        }
        if (match(TokenKind::Assign)) {
            init = parse_expr();
            if (!init) return nullptr;
        }
        if (!ty && !init) {
            diag_.report_error(peek().span, "var statement requires a type or initializer");
            return nullptr;
        }
        expect_semicolon_or_rbrace();
        return std::make_unique<Stmt>(Stmt{
            SourceSpan{start, prev().span.end},
            VarStmt{name.lexeme, std::move(ty), std::move(init), name.span},
        });
    }

    if (match(TokenKind::KwConst)) {
        if (!check(TokenKind::Ident)) {
            diag_.report_error(peek().span, "expected constant name");
            return nullptr;
        }
        const Token& name = advance();
        std::unique_ptr<TypeExpr> ty;
        if (!check(TokenKind::Assign)) {
            ty = parse_type();
        }
        if (!expect(TokenKind::Assign, "expected '=' in const statement")) {
            return nullptr;
        }
        auto init = parse_expr();
        if (!init) return nullptr;
        expect_semicolon_or_rbrace();
        return std::make_unique<Stmt>(Stmt{
            SourceSpan{start, prev().span.end},
            ConstStmt{name.lexeme, std::move(ty), std::move(init), name.span},
        });
    }

    if (match(TokenKind::KwIf)) {
        return parse_if_stmt();
    }

    if (match(TokenKind::KwFor)) {
        return parse_for_stmt();
    }

    if (check(TokenKind::KwTry) && peek(1).kind == TokenKind::KwFor) {
        advance(); // 'try'
        advance(); // 'for'
        return parse_for_stmt(true);
    }

    if (match(TokenKind::KwSwitch)) {
        return parse_switch_stmt();
    }

    if (match(TokenKind::KwComptime)) {
        if (match(TokenKind::KwIf)) {
            return parse_comptime_if_stmt();
        }
        if (match(TokenKind::KwFor)) {
            return parse_comptime_for_stmt();
        }
        diag_.report_error(peek().span, "expected 'if' or 'for' after 'comptime'");
        return nullptr;
    }

    if (match(TokenKind::KwDefer)) {
        auto call = parse_expr();
        if (!call) return nullptr;
        expect_semicolon_or_rbrace();
        const SourceSpan span{start, prev().span.end};
        return std::make_unique<Stmt>(Stmt{span, DeferStmt{std::move(call)}});
    }

    if (match(TokenKind::KwReturn)) {
        std::vector<std::unique_ptr<Expr>> values;
        if (!check(TokenKind::Semicolon) && !check(TokenKind::RBrace) && !at_end()) {
            do {
                auto val = parse_expr();
                if (!val) return nullptr;
                values.push_back(std::move(val));
            } while (match(TokenKind::Comma));
        }
        expect_semicolon_or_rbrace();
        return std::make_unique<Stmt>(Stmt{
            SourceSpan{start, prev().span.end},
            ReturnStmt{std::move(values)},
        });
    }

    if (match(TokenKind::KwBreak)) {
        expect_semicolon_or_rbrace();
        return std::make_unique<Stmt>(Stmt{SourceSpan{start, prev().span.end}, BreakStmt{}});
    }

    if (match(TokenKind::KwContinue)) {
        expect_semicolon_or_rbrace();
        return std::make_unique<Stmt>(Stmt{SourceSpan{start, prev().span.end}, ContinueStmt{}});
    }

    auto simple = parse_simple_stmt(true);
    if (!simple) return nullptr;
    expect_semicolon_or_rbrace();
    return simple;
}

bool Parser::is_assign_op(TokenKind k) noexcept {
    switch (k) {
    case TokenKind::Assign:
    case TokenKind::PlusAssign:
    case TokenKind::MinusAssign:
    case TokenKind::StarAssign:
    case TokenKind::SlashAssign:
    case TokenKind::PercentAssign:
    case TokenKind::AmpAssign:
    case TokenKind::PipeAssign:
    case TokenKind::CaretAssign:
    case TokenKind::ShlAssign:
    case TokenKind::ShrAssign:
        return true;
    default:
        return false;
    }
}

std::unique_ptr<Stmt> Parser::parse_simple_stmt(bool allow_short_decl) {
    SourceLoc start = peek().span.start;
    auto lhs = parse_expr();
    if (!lhs) return nullptr;

    // Multi-target assignment / short declaration / comma-ok map lookup
    if (match(TokenKind::Comma)) {
        std::vector<std::unique_ptr<Expr>> targets;
        targets.push_back(std::move(lhs));
        do {
            auto next_lhs = parse_expr();
            if (!next_lhs) return nullptr;
            targets.push_back(std::move(next_lhs));
        } while (match(TokenKind::Comma));

        bool is_short_decl = false;
        if (match(TokenKind::ColonAssign)) {
            if (!allow_short_decl) {
                diag_.report_error(prev().span, "short variable declaration ':=' not allowed here");
                return nullptr;
            }
            for (const auto& t : targets) {
                if (!std::holds_alternative<IdentExpr>(t->node)) {
                    diag_.report_error(t->span, "left-hand side of ':=' must be an identifier");
                    return nullptr;
                }
            }
            is_short_decl = true;
        } else if (!match(TokenKind::Assign)) {
            diag_.report_error(peek().span, "expected ':=' or '=' in multi-target assignment");
            return nullptr;
        }

        std::vector<std::unique_ptr<Expr>> values;
        do {
            auto v = parse_expr();
            if (!v) return nullptr;
            values.push_back(std::move(v));
        } while (match(TokenKind::Comma));

        if (targets.size() == 2 && values.size() == 1 &&
            std::holds_alternative<IdentExpr>(targets[0]->node) &&
            std::holds_alternative<IdentExpr>(targets[1]->node) &&
            std::holds_alternative<IndexExpr>(values[0]->node)) {
            const auto& id0 = std::get<IdentExpr>(targets[0]->node);
            const auto& id1 = std::get<IdentExpr>(targets[1]->node);
            auto& idx = std::get<IndexExpr>(values[0]->node);
            SourceSpan span{start, values[0]->span.end};
            return std::make_unique<Stmt>(Stmt{
                span,
                CommaOkStmt{id0.name, id1.name, is_short_decl,
                            std::move(idx.base), std::move(idx.index), targets[0]->span, targets[1]->span},
            });
        }
        SourceSpan span{start, values.back()->span.end};
        return std::make_unique<Stmt>(Stmt{
            span,
            MultiAssignStmt{is_short_decl, std::move(targets), std::move(values)},
        });
    }

    if (match(TokenKind::ColonAssign)) {
        if (!allow_short_decl) {
            diag_.report_error(prev().span, "short variable declaration ':=' not allowed here");
            return nullptr;
        }
        auto* id = std::get_if<IdentExpr>(&lhs->node);
        if (!id) {
            diag_.report_error(lhs->span, "left-hand side of ':=' must be an identifier");
            return nullptr;
        }
        auto rhs = parse_expr();
        if (!rhs) return nullptr;
        return std::make_unique<Stmt>(Stmt{
            SourceSpan{start, rhs->span.end},
            ShortVarStmt{id->name, std::move(rhs), lhs->span},
        });
    }

    if (is_assign_op(peek().kind)) {
        TokenKind op = advance().kind;
        auto rhs = parse_expr();
        if (!rhs) return nullptr;
        return std::make_unique<Stmt>(Stmt{
            SourceSpan{start, rhs->span.end},
            AssignStmt{op, std::move(lhs), std::move(rhs)},
        });
    }

    if (check(TokenKind::PlusPlus) || check(TokenKind::MinusMinus)) {
        TokenKind op = advance().kind;
        return std::make_unique<Stmt>(Stmt{
            SourceSpan{start, prev().span.end},
            IncDecStmt{op, std::move(lhs)},
        });
    }

    return std::make_unique<Stmt>(Stmt{lhs->span, ExprStmt{std::move(lhs)}});
}

std::unique_ptr<Stmt> Parser::parse_if_stmt() {
    SourceLoc start = prev().span.start;
    bool saved_allow = allow_struct_lit_;
    allow_struct_lit_ = false;

    auto first = parse_simple_stmt(true);
    if (!first) {
        allow_struct_lit_ = saved_allow;
        return nullptr;
    }

    std::unique_ptr<Stmt> init;
    std::unique_ptr<Expr> cond;

    if (match(TokenKind::Semicolon)) {
        mark(SyntaxRole::HeaderSemicolon);
        init = std::move(first);
        cond = parse_expr();
    } else if (auto* es = std::get_if<ExprStmt>(&first->node)) {
        cond = std::move(es->expr);
    } else {
        allow_struct_lit_ = saved_allow;
        diag_.report_error(first->span, "expected ';' and condition after if init statement");
        return nullptr;
    }

    allow_struct_lit_ = saved_allow;
    if (!cond) return nullptr;

    auto then_blk = parse_block();
    if (!then_blk) return nullptr;

    std::unique_ptr<Stmt> else_stmt;
    bool handled_semi = false;
    if (match(TokenKind::KwElse)) {
        if (match(TokenKind::KwIf)) {
            else_stmt = parse_if_stmt();
            handled_semi = true;
        } else {
            auto else_blk = parse_block();
            if (!else_blk) return nullptr;
            SourceSpan sp = else_blk->span;
            else_stmt = std::make_unique<Stmt>(Stmt{sp, std::move(else_blk)});
        }
        if (!else_stmt) return nullptr;
    }

    if (!handled_semi) {
        expect_semicolon_or_rbrace();
    }
    return std::make_unique<Stmt>(Stmt{
        SourceSpan{start, prev().span.end},
        IfStmt{std::move(init), std::move(cond), std::move(then_blk), std::move(else_stmt)},
    });
}

std::unique_ptr<Stmt> Parser::parse_for_stmt(bool is_try) {
    SourceLoc start = prev().span.start;

    // Range loop forms:
    // 1. for range iterable { ... }
    // 2. for k := range iterable { ... }
    // 3. for k, v := range iterable { ... }
    if (check(TokenKind::KwRange) ||
        (check(TokenKind::Ident) && peek(1).kind == TokenKind::ColonAssign && peek(2).kind == TokenKind::KwRange) ||
        (check(TokenKind::Ident) && peek(1).kind == TokenKind::Comma && peek(2).kind == TokenKind::Ident &&
         peek(3).kind == TokenKind::ColonAssign && peek(4).kind == TokenKind::KwRange)) {
        std::string key_name = "_";
        std::optional<std::string> val_name;
        SourceSpan key_span{}, val_span{};
        bool has_key = false;
        if (!match(TokenKind::KwRange)) {
            has_key = true;
            const Token& key = advance();
            key_name = key.lexeme;
            key_span = key.span;
            if (match(TokenKind::Comma)) {
                const Token& val = advance();
                val_name = val.lexeme;
                val_span = val.span;
            }
            advance(); // ':='
            advance(); // 'range'
        }
        bool saved_allow = allow_struct_lit_;
        allow_struct_lit_ = false;
        auto iterable = parse_expr();
        allow_struct_lit_ = saved_allow;
        if (!iterable) return nullptr;
        auto body = parse_block();
        if (!body) return nullptr;
        expect_semicolon_or_rbrace();
        return std::make_unique<Stmt>(Stmt{
            SourceSpan{start, prev().span.end},
            ForRangeStmt{std::move(key_name), std::move(val_name), std::move(iterable), std::move(body), has_key,
                         is_try, key_span, val_span},
        });
    }

    if (is_try) {
        diag_.report_error(prev().span, "'try for' requires a 'range' clause");
    }

    std::unique_ptr<Stmt> init;
    std::unique_ptr<Expr> cond;
    std::unique_ptr<Stmt> post;

    if (!check(TokenKind::LBrace)) {
        bool saved_allow = allow_struct_lit_;
        allow_struct_lit_ = false;

        if (match(TokenKind::Semicolon)) {
            mark(SyntaxRole::HeaderSemicolon);
            if (!check(TokenKind::Semicolon)) {
                cond = parse_expr();
                if (!cond) {
                    allow_struct_lit_ = saved_allow;
                    return nullptr;
                }
            }
            if (!expect(TokenKind::Semicolon, "expected ';' in for clause")) {
                allow_struct_lit_ = saved_allow;
                return nullptr;
            }
            mark(SyntaxRole::HeaderSemicolon);
            if (!check(TokenKind::LBrace)) {
                post = parse_simple_stmt(false);
                if (!post) {
                    allow_struct_lit_ = saved_allow;
                    return nullptr;
                }
            }
        } else {
            auto first = parse_simple_stmt(true);
            if (!first) {
                allow_struct_lit_ = saved_allow;
                return nullptr;
            }
            if (match(TokenKind::Semicolon)) {
                mark(SyntaxRole::HeaderSemicolon);
                init = std::move(first);
                if (!check(TokenKind::Semicolon)) {
                    cond = parse_expr();
                    if (!cond) {
                        allow_struct_lit_ = saved_allow;
                        return nullptr;
                    }
                }
                if (!expect(TokenKind::Semicolon, "expected ';' in for clause")) {
                    allow_struct_lit_ = saved_allow;
                    return nullptr;
                }
                mark(SyntaxRole::HeaderSemicolon);
                if (!check(TokenKind::LBrace)) {
                    post = parse_simple_stmt(false);
                    if (!post) {
                        allow_struct_lit_ = saved_allow;
                        return nullptr;
                    }
                }
            } else if (auto* es = std::get_if<ExprStmt>(&first->node)) {
                cond = std::move(es->expr);
            } else {
                allow_struct_lit_ = saved_allow;
                diag_.report_error(first->span, "for condition must be an expression");
                return nullptr;
            }
        }

        allow_struct_lit_ = saved_allow;
    }

    auto body = parse_block();
    if (!body) return nullptr;
    expect_semicolon_or_rbrace();

    return std::make_unique<Stmt>(Stmt{
        SourceSpan{start, prev().span.end},
        ForStmt{std::move(init), std::move(cond), std::move(post), std::move(body)},
    });
}

std::unique_ptr<Stmt> Parser::parse_switch_stmt() {
    SourceLoc start = prev().span.start;
    if (match(TokenKind::KwType)) {
        return parse_type_switch_stmt(start);
    }
    bool saved_allow = allow_struct_lit_;
    allow_struct_lit_ = false;

    std::unique_ptr<Stmt> init;
    std::unique_ptr<Expr> tag;

    if (!check(TokenKind::LBrace)) {
        if (match(TokenKind::Semicolon)) {
            mark(SyntaxRole::HeaderSemicolon);
            if (!check(TokenKind::LBrace)) {
                tag = parse_expr();
                if (!tag) {
                    allow_struct_lit_ = saved_allow;
                    return nullptr;
                }
            }
        } else {
            auto first = parse_simple_stmt(true);
            if (!first) {
                allow_struct_lit_ = saved_allow;
                return nullptr;
            }
            if (match(TokenKind::Semicolon)) {
                mark(SyntaxRole::HeaderSemicolon);
                init = std::move(first);
                if (!check(TokenKind::LBrace)) {
                    tag = parse_expr();
                    if (!tag) {
                        allow_struct_lit_ = saved_allow;
                        return nullptr;
                    }
                }
            } else if (auto* es = std::get_if<ExprStmt>(&first->node)) {
                tag = std::move(es->expr);
            } else {
                allow_struct_lit_ = saved_allow;
                diag_.report_error(first->span, "expected ';' after switch init statement");
                return nullptr;
            }
        }
    }

    allow_struct_lit_ = saved_allow;
    if (!expect(TokenKind::LBrace, "expected '{' in switch statement")) {
        return nullptr;
    }
    mark(SyntaxRole::SwitchBlock);
    consume_semicolons();

    std::vector<SwitchClauseVariant> clauses;
    auto saved_type_switch = std::exchange(type_switch_, std::nullopt);
    std::optional<EnumSwitchContext> enum_ctx;
    if (tag) {
        // A space keeps the name from clashing with any identifier.
        enum_ctx = EnumSwitchContext{std::format("switch enum {}", enum_switch_count_++)};
    }
    auto saved_enum_switch = std::exchange(enum_switch_, std::move(enum_ctx));
    const bool clauses_ok = parse_switch_clauses(clauses);
    type_switch_ = std::move(saved_type_switch);
    enum_ctx = std::exchange(enum_switch_, std::move(saved_enum_switch));
    if (!clauses_ok) {
        return nullptr;
    }

    expect(TokenKind::RBrace, "expected '}' closing switch");
    expect_semicolon_or_rbrace();
    if (enum_ctx && enum_ctx->used) {
        // A case binds a payload: the tag goes in a hidden variable, which each
        // binding case reads as `v := <hidden variable>`.
        const SourceSpan span{start, prev().span.end};
        const SourceSpan tag_span = tag->span;
        auto value_decl = std::make_unique<Stmt>(Stmt{tag_span, ShortVarStmt{enum_ctx->value_name, std::move(tag)}});
        auto hidden = std::make_unique<Expr>(Expr{tag_span, IdentExpr{enum_ctx->value_name}});
        auto sw = std::make_unique<Stmt>(Stmt{span, SwitchStmt{std::move(value_decl), std::move(hidden), std::move(clauses)}});
        if (!init) {
            return sw;
        }
        auto block = std::make_unique<BlockStmt>();
        block->span = span;
        block->stmts.push_back(std::move(init));
        block->stmts.push_back(std::move(sw));
        return std::make_unique<Stmt>(Stmt{span, std::move(block)});
    }
    return std::make_unique<Stmt>(Stmt{
        SourceSpan{start, prev().span.end},
        SwitchStmt{std::move(init), std::move(tag), std::move(clauses)},
    });
}

// Parses `switch type [init;] [v :=] x { ... }` after `switch type`. The value
// of x goes in a hidden variable, the switch's tag, and each case that binds v
// starts with `v := <hidden variable>`, which the checker gives the case's type.
std::unique_ptr<Stmt> Parser::parse_type_switch_stmt(SourceLoc start) {
    bool saved_allow = allow_struct_lit_;
    allow_struct_lit_ = false;
    std::unique_ptr<Stmt> init;
    std::unique_ptr<Stmt> head = parse_simple_stmt(true);
    if (head && match(TokenKind::Semicolon)) {
        mark(SyntaxRole::HeaderSemicolon);
        init = std::move(head);
        head = parse_simple_stmt(true);
    }
    allow_struct_lit_ = saved_allow;
    if (!head) {
        return nullptr;
    }

    TypeSwitchContext ctx;
    std::unique_ptr<Expr> subject;
    if (auto* sv = std::get_if<ShortVarStmt>(&head->node)) {
        if (sv->name != "_") {
            ctx.bind_name = sv->name;
            ctx.bind_span = sv->name_span;
        }
        subject = std::move(sv->init);
    } else if (auto* es = std::get_if<ExprStmt>(&head->node)) {
        subject = std::move(es->expr);
    } else {
        diag_.report_error(head->span, "expected 'name := value' or a value after 'switch type'");
        return nullptr;
    }
    // A space keeps the name from clashing with any identifier.
    ctx.value_name = std::format("switch type {}", type_switch_count_++);
    const SourceSpan subject_span = subject->span;
    auto value_decl = std::make_unique<Stmt>(Stmt{subject_span, ShortVarStmt{ctx.value_name, std::move(subject)}});
    auto tag = std::make_unique<Expr>(Expr{subject_span, IdentExpr{ctx.value_name}});

    if (!expect(TokenKind::LBrace, "expected '{' in switch statement")) {
        return nullptr;
    }
    mark(SyntaxRole::SwitchBlock);
    consume_semicolons();

    std::vector<SwitchClauseVariant> clauses;
    auto saved_type_switch = std::exchange(type_switch_, std::move(ctx));
    const bool clauses_ok = parse_switch_clauses(clauses);
    type_switch_ = std::move(saved_type_switch);
    if (!clauses_ok) {
        return nullptr;
    }

    expect(TokenKind::RBrace, "expected '}' closing switch");
    expect_semicolon_or_rbrace();
    const SourceSpan span{start, prev().span.end};
    auto sw = std::make_unique<Stmt>(Stmt{
        span,
        SwitchStmt{std::move(value_decl), std::move(tag), std::move(clauses), true},
    });
    if (!init) {
        return sw;
    }
    // The init statement's scope is the switch's, so both go in a block.
    auto block = std::make_unique<BlockStmt>();
    block->span = span;
    block->stmts.push_back(std::move(init));
    block->stmts.push_back(std::move(sw));
    return std::make_unique<Stmt>(Stmt{span, std::move(block)});
}

bool Parser::looks_like_comptime_switch_clause(size_t idx) const noexcept {
    if (peek(idx).kind != TokenKind::KwComptime) {
        return false;
    }
    TokenKind next = peek(idx + 1).kind;
    if (next != TokenKind::KwIf && next != TokenKind::KwFor) {
        return false;
    }
    size_t i = idx + 2;
    int paren_depth = 0;
    int bracket_depth = 0;
    while (true) {
        TokenKind tk = peek(i).kind;
        if (tk == TokenKind::Eof) {
            return false;
        }
        if (tk == TokenKind::LParen) {
            ++paren_depth;
        } else if (tk == TokenKind::RParen) {
            if (paren_depth > 0) --paren_depth;
        } else if (tk == TokenKind::LBracket) {
            ++bracket_depth;
        } else if (tk == TokenKind::RBracket) {
            if (bracket_depth > 0) --bracket_depth;
        } else if (tk == TokenKind::LBrace && paren_depth == 0 && bracket_depth == 0) {
            // Check whether this '{' opens the clause block (not a struct/slice literal?
            // Note: comptime if/for disallows struct literals, and slice/map literals are rare,
            // while the clause block always starts with case/default/comptime or '}'.)
            size_t j = i + 1;
            while (peek(j).kind == TokenKind::Semicolon) {
                ++j;
            }
            TokenKind body_tok = peek(j).kind;
            if (body_tok == TokenKind::KwCase || body_tok == TokenKind::KwDefault) {
                return true;
            }
            if (body_tok == TokenKind::KwComptime) {
                return looks_like_comptime_switch_clause(j);
            }
            return false;
        } else if (tk == TokenKind::Semicolon && paren_depth == 0 && bracket_depth == 0) {
            return false;
        }
        ++i;
    }
}

bool Parser::parse_switch_clauses(std::vector<SwitchClauseVariant>& out) {
    while (!at_end() && !check(TokenKind::RBrace)) {
        if (check(TokenKind::KwComptime)) {
            advance();
            mark(SyntaxRole::CaseStart);
            if (match(TokenKind::KwIf)) {
                auto cif = parse_comptime_switch_if();
                if (!cif) return false;
                out.push_back(std::move(cif));
            } else if (match(TokenKind::KwFor)) {
                auto cfor = parse_comptime_switch_for();
                if (!cfor) return false;
                out.push_back(std::move(cfor));
            } else {
                diag_.report_error(peek().span, "expected 'if' or 'for' after 'comptime' in switch body");
                return false;
            }
            consume_semicolons();
            continue;
        }

        SourceLoc c_start = peek().span.start;
        SwitchCase sc;
        std::string enum_bind_name;
        SourceSpan enum_bind_span{};
        if (type_switch_ && match(TokenKind::KwCase)) {
            mark(SyntaxRole::CaseStart);
            do {
                if (check(TokenKind::KwNil)) {
                    if (sc.has_nil) {
                        diag_.report_error(peek().span, "duplicate 'nil' in switch type case");
                    }
                    advance();
                    sc.has_nil = true;
                    continue;
                }
                auto ct = parse_type();
                if (!ct) return false;
                sc.types.push_back(std::move(ct));
            } while (match(TokenKind::Comma));
        } else if (match(TokenKind::KwCase)) {
            mark(SyntaxRole::CaseStart);
            do {
                auto ce = parse_expr();
                if (!ce) return false;
                sc.exprs.push_back(std::move(ce));
            } while (match(TokenKind::Comma));
            // `.name(_)` matches an enum variant; `.name(v)`, alone in its case,
            // matches it and binds its payload to v.
            for (auto& ce : sc.exprs) {
                auto* call = std::get_if<CallExpr>(&ce->node);
                const IdentExpr* arg = call != nullptr && call->args.size() == 1 && !call->spread
                                           ? std::get_if<IdentExpr>(&call->args[0]->node)
                                           : nullptr;
                if (arg == nullptr || !std::holds_alternative<DotIdentExpr>(call->callee->node)) continue;
                if (arg->name == "_") {
                    ce = std::move(call->callee);
                } else if (enum_switch_ && sc.exprs.size() == 1) {
                    enum_bind_name = arg->name;
                    enum_bind_span = call->args[0]->span;
                    enum_switch_->used = true;
                    ce = std::move(call->callee);
                }
            }
        } else if (match(TokenKind::KwDefault)) {
            mark(SyntaxRole::CaseStart);
            sc.is_default = true;
        } else {
            diag_.report_error(peek().span, "expected 'case', 'default', or 'comptime' in switch body");
            return false;
        }
        if (!expect(TokenKind::Colon, "expected ':' after switch case")) {
            return false;
        }
        mark(SyntaxRole::CaseColon);
        consume_semicolons();
        if (!enum_bind_name.empty()) {
            const SourceSpan bind_span{c_start, prev().span.end};
            sc.body.push_back(std::make_unique<Stmt>(Stmt{
                bind_span,
                ShortVarStmt{std::move(enum_bind_name),
                             std::make_unique<Expr>(Expr{bind_span, IdentExpr{enum_switch_->value_name}}),
                             enum_bind_span},
            }));
            sc.binds = true;
        }
        if (type_switch_ && !type_switch_->bind_name.empty()) {
            const SourceSpan bind_span{c_start, prev().span.end};
            sc.body.push_back(std::make_unique<Stmt>(Stmt{
                bind_span,
                ShortVarStmt{type_switch_->bind_name,
                             std::make_unique<Expr>(Expr{bind_span, IdentExpr{type_switch_->value_name}}),
                             type_switch_->bind_span},
            }));
            sc.binds = true;
        }

        while (!at_end() && !check(TokenKind::RBrace) &&
               !check(TokenKind::KwCase) && !check(TokenKind::KwDefault) &&
               !(check(TokenKind::KwComptime) && looks_like_comptime_switch_clause(0))) {
            auto st = parse_stmt();
            if (st) {
                sc.body.push_back(std::move(st));
            } else {
                while (!at_end() && !check(TokenKind::Semicolon) &&
                       !check(TokenKind::RBrace) && !check(TokenKind::KwCase) &&
                       !check(TokenKind::KwDefault)) {
                    advance();
                }
            }
            consume_semicolons();
        }
        sc.span = SourceSpan{c_start, prev().span.end};
        out.push_back(std::move(sc));
    }
    return true;
}

std::unique_ptr<ComptimeSwitchIf> Parser::parse_comptime_switch_if() {
    SourceLoc start = prev().span.start;
    bool saved_allow = allow_struct_lit_;
    allow_struct_lit_ = false;
    auto cond = parse_expr();
    allow_struct_lit_ = saved_allow;
    if (!cond) return nullptr;

    if (!expect(TokenKind::LBrace, "expected '{' after 'comptime if' condition in switch")) {
        return nullptr;
    }
    mark(SyntaxRole::ClauseBlock);
    consume_semicolons();
    std::vector<SwitchClauseVariant> then_clauses;
    if (!parse_switch_clauses(then_clauses)) {
        return nullptr;
    }
    if (!expect(TokenKind::RBrace, "expected '}' closing 'comptime if' in switch")) {
        return nullptr;
    }

    std::vector<SwitchClauseVariant> else_clauses;
    if (match(TokenKind::KwElse)) {
        if (match(TokenKind::KwComptime)) {
            if (!expect(TokenKind::KwIf, "expected 'if' after 'else comptime'")) {
                return nullptr;
            }
            auto nested = parse_comptime_switch_if();
            if (!nested) return nullptr;
            else_clauses.push_back(std::move(nested));
        } else {
            if (!expect(TokenKind::LBrace, "expected '{' after 'else' in switch")) {
                return nullptr;
            }
            mark(SyntaxRole::ClauseBlock);
            consume_semicolons();
            if (!parse_switch_clauses(else_clauses)) {
                return nullptr;
            }
            if (!expect(TokenKind::RBrace, "expected '}' closing 'else' in switch")) {
                return nullptr;
            }
        }
    }
    return std::make_unique<ComptimeSwitchIf>(ComptimeSwitchIf{
        SourceSpan{start, prev().span.end}, std::move(cond), std::move(then_clauses), std::move(else_clauses)});
}

std::unique_ptr<ComptimeSwitchFor> Parser::parse_comptime_switch_for() {
    SourceLoc start = prev().span.start;
    if (!check(TokenKind::Ident)) {
        diag_.report_error(peek().span, "expected loop variable name in 'comptime for'");
        return nullptr;
    }
    std::string field_var = advance().lexeme;
    if (!expect(TokenKind::ColonAssign, "expected ':=' in 'comptime for'")) {
        return nullptr;
    }
    if (!expect(TokenKind::KwRange, "expected 'range' in 'comptime for'")) {
        return nullptr;
    }
    if (!check(TokenKind::Ident) || (peek().lexeme != "fields_of" && peek().lexeme != "variants_of")) {
        diag_.report_error(peek().span, "expected 'fields_of<T>()' or 'variants_of<T>()' in 'comptime for'");
        return nullptr;
    }
    const bool is_variants = peek().lexeme == "variants_of";
    const std::string iter_name = advance().lexeme;
    if (!expect(TokenKind::Lt, std::format("expected '<' after '{}'", iter_name))) {
        return nullptr;
    }
    mark(SyntaxRole::GenericList);
    auto target_type = parse_type();
    if (!target_type) return nullptr;
    match(TokenKind::Comma);
    if (!expect_gt(std::format("expected '>' closing '{}<...>'", iter_name))) {
        return nullptr;
    }
    if (!expect(TokenKind::LParen, std::format("expected '(' after '{}<...>'", iter_name))) {
        return nullptr;
    }
    mark(SyntaxRole::AttachedList);
    if (!expect(TokenKind::RParen, std::format("expected ')' after '{}<...>('", iter_name))) {
        return nullptr;
    }
    if (!expect(TokenKind::LBrace, "expected '{' in 'comptime for' switch body")) {
        return nullptr;
    }
    mark(SyntaxRole::ClauseBlock);
    consume_semicolons();
    std::vector<SwitchClauseVariant> body_clauses;
    if (!parse_switch_clauses(body_clauses)) {
        return nullptr;
    }
    if (!expect(TokenKind::RBrace, "expected '}' closing 'comptime for' in switch")) {
        return nullptr;
    }
    return std::make_unique<ComptimeSwitchFor>(ComptimeSwitchFor{
        SourceSpan{start, prev().span.end}, std::move(field_var), std::move(target_type), std::move(body_clauses),
        is_variants});
}

std::unique_ptr<Stmt> Parser::parse_comptime_if_stmt() {
    SourceLoc start = prev().span.start;
    bool saved_allow = allow_struct_lit_;
    allow_struct_lit_ = false;
    auto cond = parse_expr();
    allow_struct_lit_ = saved_allow;
    if (!cond) return nullptr;

    auto then_blk = parse_block();
    if (!then_blk) return nullptr;

    std::unique_ptr<Stmt> else_stmt;
    bool handled_semi = false;
    if (match(TokenKind::KwElse)) {
        if (match(TokenKind::KwComptime)) {
            if (!expect(TokenKind::KwIf, "expected 'if' after 'else comptime'")) {
                return nullptr;
            }
            else_stmt = parse_comptime_if_stmt();
            handled_semi = true;
        } else {
            auto else_blk = parse_block();
            if (!else_blk) return nullptr;
            SourceSpan sp = else_blk->span;
            else_stmt = std::make_unique<Stmt>(Stmt{sp, std::move(else_blk)});
        }
        if (!else_stmt) return nullptr;
    }

    if (!handled_semi) {
        expect_semicolon_or_rbrace();
    }
    return std::make_unique<Stmt>(Stmt{
        SourceSpan{start, prev().span.end},
        ComptimeIfStmt{std::move(cond), std::move(then_blk), std::move(else_stmt)},
    });
}

std::unique_ptr<Stmt> Parser::parse_comptime_for_stmt() {
    SourceLoc start = prev().span.start;
    if (!check(TokenKind::Ident)) {
        diag_.report_error(peek().span, "expected loop variable name in 'comptime for'");
        return nullptr;
    }
    std::string field_var = advance().lexeme;
    if (!expect(TokenKind::ColonAssign, "expected ':=' in 'comptime for'")) {
        return nullptr;
    }
    if (!expect(TokenKind::KwRange, "expected 'range' in 'comptime for'")) {
        return nullptr;
    }
    if (!check(TokenKind::Ident) || (peek().lexeme != "fields_of" && peek().lexeme != "variants_of")) {
        diag_.report_error(peek().span, "expected 'fields_of<T>()' or 'variants_of<T>()' in 'comptime for'");
        return nullptr;
    }
    const bool is_variants = peek().lexeme == "variants_of";
    const std::string iter_name = advance().lexeme;
    if (!expect(TokenKind::Lt, std::format("expected '<' after '{}'", iter_name))) {
        return nullptr;
    }
    mark(SyntaxRole::GenericList);
    auto target_type = parse_type();
    if (!target_type) return nullptr;
    match(TokenKind::Comma);
    if (!expect_gt(std::format("expected '>' closing '{}<...>'", iter_name))) {
        return nullptr;
    }
    if (!expect(TokenKind::LParen, std::format("expected '(' after '{}<...>'", iter_name))) {
        return nullptr;
    }
    mark(SyntaxRole::AttachedList);
    if (!expect(TokenKind::RParen, std::format("expected ')' after '{}<...>('", iter_name))) {
        return nullptr;
    }
    auto body = parse_block();
    if (!body) return nullptr;
    expect_semicolon_or_rbrace();
    return std::make_unique<Stmt>(Stmt{
        SourceSpan{start, prev().span.end},
        ComptimeForStmt{std::move(field_var), std::move(target_type), std::move(body), is_variants},
    });
}

} // namespace baf_lang
