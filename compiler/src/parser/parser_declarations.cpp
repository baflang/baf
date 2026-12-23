#include "parser/parser.hpp"

#include <format>
#include <utility>

namespace baf_lang {

std::optional<ImportSpec> Parser::parse_import_spec() {
    SourceLoc start = peek().span.start;
    std::optional<std::string> alias;
    if (check(TokenKind::Ident)) {
        alias = advance().lexeme;
    }
    if (!check(TokenKind::StringLit)) {
        diag_.report_error(peek().span, "expected import path string literal");
        return std::nullopt;
    }
    Token path_tok = advance();
    return ImportSpec{SourceSpan{start, path_tok.span.end}, std::move(alias), path_tok.str_val};
}

void Parser::parse_import_decl(std::vector<ImportSpec>& imports) {
    if (match(TokenKind::LParen)) {
        mark(SyntaxRole::Block);
        consume_semicolons();
        while (!at_end() && !check(TokenKind::RParen)) {
            if (auto spec = parse_import_spec()) {
                imports.push_back(std::move(*spec));
            } else {
                while (!at_end() && !check(TokenKind::Semicolon) && !check(TokenKind::RParen)) {
                    advance();
                }
            }
            if (check(TokenKind::Semicolon)) {
                consume_semicolons();
            } else if (!check(TokenKind::RParen)) {
                diag_.report_error(peek().span, "expected newline or ')' in import list");
                break;
            }
        }
        expect(TokenKind::RParen, "expected ')' closing import group");
        expect(TokenKind::Semicolon, "expected newline or ';' after import declaration");
        return;
    }

    if (auto spec = parse_import_spec()) {
        imports.push_back(std::move(*spec));
    }
    expect(TokenKind::Semicolon, "expected newline or ';' after import declaration");
}

namespace {
constexpr const char* kAttrTargets =
    "attributes are only supported on functions, structs, enums, type aliases and struct fields";
} // namespace

std::vector<AttrSpec> Parser::parse_attrs() {
    std::vector<AttrSpec> attrs;
    while (match(TokenKind::At)) {
        SourceLoc start = prev().span.start;
        if (!check(TokenKind::Ident)) {
            diag_.report_error(peek().span, "expected attribute struct name after '@'");
            return attrs;
        }
        const SourceSpan first_span = peek().span;
        std::string first = advance().lexeme;
        std::string pkg_alias;
        std::string type_name;
        if (match(TokenKind::Dot)) {
            if (!check(TokenKind::Ident)) {
                diag_.report_error(peek().span, "expected attribute struct name after '.'");
                return attrs;
            }
            pkg_alias = std::move(first);
            type_name = advance().lexeme;
        } else {
            type_name = std::move(first);
        }
        const SourceLoc name_end = prev().span.end;
        std::vector<std::unique_ptr<TypeExpr>> type_args;
        if (check(TokenKind::Lt)) {
            const SourceSpan args_span = peek().span;
            type_args = parse_type_arg_list();
            if (type_args.empty()) return attrs;
            if (check(TokenKind::LParen)) {
                diag_.report_error(args_span, "an attribute function takes its type argument from what it annotates");
            }
        }
        if (match(TokenKind::LParen)) {
            std::unique_ptr<Expr> callee;
            if (pkg_alias.empty()) {
                callee = std::make_unique<Expr>(Expr{first_span, IdentExpr{std::move(type_name)}});
            } else {
                const SourceSpan callee_span{first_span.start, name_end};
                auto pkg = std::make_unique<Expr>(Expr{first_span, IdentExpr{std::move(pkg_alias)}});
                callee = std::make_unique<Expr>(Expr{callee_span, FieldExpr{std::move(pkg), std::move(type_name)}});
            }
            auto call = parse_call_args(std::move(callee));
            if (!call) return attrs;
            const SourceSpan span{start, call->span.end};
            attrs.push_back(AttrSpec{span, std::move(call)});
            mark(SyntaxRole::AttributeEnd);
            consume_semicolons();
            continue;
        }
        if (!check(TokenKind::LBrace)) {
            diag_.report_error(peek().span, "expected '{' or '(' after attribute name (use @Attr{...} or @func(...))");
            return attrs;
        }
        bool saved_allow = allow_struct_lit_;
        allow_struct_lit_ = true;
        auto lit = parse_struct_lit(std::move(pkg_alias), std::move(type_name), std::move(type_args), start);
        allow_struct_lit_ = saved_allow;
        if (!lit) return attrs;
        SourceSpan span{start, lit->span.end};
        attrs.push_back(AttrSpec{span, std::move(lit)});
        mark(SyntaxRole::AttributeEnd);
        consume_semicolons();
    }
    return attrs;
}

std::optional<Decl> Parser::parse_top_decl() {
    SourceLoc start = peek().span.start;
    auto attrs = parse_attrs();
    if (diag_.has_errors() && at_end()) return std::nullopt;
    if (!attrs.empty()) {
        start = peek().span.start;
    }

    bool is_public = match(TokenKind::KwPub);
    bool is_attr = match(TokenKind::KwAttr);
    bool is_extern = match(TokenKind::KwExtern);
    std::optional<Token> library;
    if (is_extern && check(TokenKind::StringLit)) {
        library = advance();
        if (library->str_val.empty()) {
            diag_.report_error(library->span, "expected a library name such as \"c\" after 'extern'");
        }
    }
    bool is_intrinsic = match(TokenKind::KwIntrinsic);
    // Only a modifier here, so that 'runtime' stays available as a name.
    const bool is_runtime = check(TokenKind::Ident) && peek().lexeme == "runtime" &&
                            peek(1).kind == TokenKind::KwFn;
    if (is_runtime) {
        advance();
    }
    const bool is_asm = check(TokenKind::Ident) && peek().lexeme == "asm" && peek(1).kind == TokenKind::KwFn;
    if (is_asm) {
        advance();
        if (is_extern || is_intrinsic || is_runtime || is_attr) {
            diag_.report_error(prev().span, "'asm' cannot be combined with another function modifier");
            return std::nullopt;
        }
    }

    if (is_extern && is_intrinsic) {
        diag_.report_error(prev().span, "function cannot be both 'extern' and 'intrinsic'");
        return std::nullopt;
    }
    if (is_intrinsic && is_runtime) {
        diag_.report_error(prev().span, "function cannot be both 'intrinsic' and 'runtime'");
        return std::nullopt;
    }
    if (is_attr && (is_extern || is_intrinsic || is_runtime ||
                    !(check(TokenKind::KwType) || check(TokenKind::KwFn)))) {
        diag_.report_error(peek().span, "'attr' is only supported on 'fn' and 'type ... struct' declarations");
        return std::nullopt;
    }
    if (is_extern && !check(TokenKind::KwFn)) {
        diag_.report_error(peek().span, "'extern' is only supported on 'fn' declarations");
        return std::nullopt;
    }
    if (is_intrinsic && !check(TokenKind::KwFn)) {
        diag_.report_error(peek().span, "'intrinsic' is only supported on 'fn' declarations");
        return std::nullopt;
    }

    if (match(TokenKind::KwFn)) {
        auto fn = is_asm ? parse_asm_func_decl(is_public, start)
                         : parse_func_decl(is_public, is_extern, is_intrinsic, start);
        if (!fn) return std::nullopt;
        if (library) {
            if (fn->is_exported) {
                diag_.report_error(library->span, "'extern' function with a body cannot name a library");
            }
            fn->library = library->str_val;
        }
        fn->is_runtime = is_runtime || is_asm;
        fn->is_attr = is_attr;
        if (is_attr && fn->receiver) {
            diag_.report_error(fn->receiver->span, "'attr' function cannot be a method");
            return std::nullopt;
        }
        if (is_attr && fn->type_params.size() > 1) {
            diag_.report_error(fn->type_params[1].span,
                               "'attr' function takes at most one type parameter, the type it annotates");
            return std::nullopt;
        }
        fn->attrs = std::move(attrs);
        SourceSpan span = fn->span;
        return Decl{span, std::move(*fn)};
    }
    if (match(TokenKind::KwType)) {
        return parse_type_decl(is_public, is_attr, std::move(attrs), start);
    }
    if (match(TokenKind::KwVar)) {
        if (!attrs.empty()) {
            diag_.report_error(attrs[0].span, kAttrTargets);
        }
        auto v = parse_top_var_decl(is_public, start);
        if (!v) return std::nullopt;
        SourceSpan span = v->span;
        return Decl{span, std::move(*v)};
    }
    if (match(TokenKind::KwConst)) {
        if (!attrs.empty()) {
            diag_.report_error(attrs[0].span, kAttrTargets);
        }
        auto c = parse_top_const_decl(is_public, start);
        if (!c) return std::nullopt;
        SourceSpan span = c->span;
        return Decl{span, std::move(*c)};
    }

    diag_.report_error(peek().span,
                       std::format("expected top-level declaration, got '{}'",
                                   peek().lexeme.empty() ? std::string(token_kind_name(peek().kind)) : peek().lexeme));
    advance();
    return std::nullopt;
}

std::vector<TypeParam> Parser::parse_type_param_list() {
    std::vector<TypeParam> tparams;
    if (!expect(TokenKind::Lt, "expected '<' starting type parameter list")) {
        return tparams;
    }
    mark(SyntaxRole::GenericList);
    while (!at_end() && !check_gt()) {
        if (!check(TokenKind::Ident)) {
            diag_.report_error(peek().span, "expected type parameter name");
            return tparams;
        }
        Token name_tok = advance();
        std::unique_ptr<TypeExpr> constraint;
        if (!check(TokenKind::Comma) && !check_gt()) {
            constraint = parse_type();
            if (!constraint) return tparams;
        }
        SourceLoc end_loc = constraint ? constraint->span.end : name_tok.span.end;
        tparams.push_back(TypeParam{SourceSpan{name_tok.span.start, end_loc}, name_tok.lexeme, std::move(constraint)});
        if (!match(TokenKind::Comma)) {
            break;
        }
        if (check_gt()) {
            break;
        }
    }
    if (tparams.empty()) {
        diag_.report_error(peek().span, "type parameter list cannot be empty");
    }
    expect_gt("expected '>' closing type parameter list");
    return tparams;
}

std::vector<Param> Parser::parse_param_list() {
    std::vector<Param> params;
    if (!expect(TokenKind::LParen, "expected '('")) {
        return params;
    }
    mark(SyntaxRole::AttachedList);
    if (check(TokenKind::RParen)) {
        advance();
        return params;
    }

    while (!at_end() && !check(TokenKind::RParen)) {
        struct PendingName {
            std::string name;
            SourceSpan span;
        };
        std::vector<PendingName> group;
        do {
            if (!check(TokenKind::Ident)) {
                diag_.report_error(peek().span, "expected parameter name");
                return params;
            }
            Token name_tok = advance();
            group.push_back(PendingName{name_tok.lexeme, name_tok.span});
        } while (match(TokenKind::Comma));

        bool is_variadic = match(TokenKind::Ellipsis);
        if (is_variadic && group.size() > 1) {
            diag_.report_error(prev().span, "variadic parameter cannot share a type with multiple names");
        }

        auto type = parse_type();
        if (!type) {
            return params;
        }
        for (size_t i = 0; i < group.size(); ++i) {
            std::unique_ptr<TypeExpr> ty_copy =
                (i + 1 == group.size()) ? std::move(type) : clone_type_expr(type.get());
            bool variadic_param = is_variadic && (i + 1 == group.size());
            params.push_back(Param{group[i].span, std::move(group[i].name), std::move(ty_copy), variadic_param});
        }

        if (!match(TokenKind::Comma)) {
            break;
        }
        if (check(TokenKind::RParen)) {
            break;
        }
        if (is_variadic) {
            diag_.report_error(prev().span, "variadic parameter must be the last parameter");
        }
    }

    expect(TokenKind::RParen, "expected ')' after parameter list");
    return params;
}

// An assembly function has an ordinary signature and a body of string literals, one for each line.
std::optional<FuncDecl> Parser::parse_asm_func_decl(bool is_public, SourceLoc start) {
    FuncDecl fn;
    fn.is_public = is_public;
    fn.is_asm = true;
    fn.is_extern = true; // The module's assembly defines its symbol.
    if (!check(TokenKind::Ident)) {
        diag_.report_error(peek().span, "expected function name after 'asm fn'");
        return std::nullopt;
    }
    fn.name = advance().lexeme;
    fn.params = parse_param_list();
    if (check(TokenKind::LBrace)) {
        diag_.report_error(peek().span, "expected return type (use 'void' for no return value)");
        return std::nullopt;
    }
    fn.return_type = parse_return_types();
    if (!fn.return_type) return std::nullopt;
    if (!expect(TokenKind::LBrace, "expected '{' for function body")) return std::nullopt;
    consume_semicolons();
    while (!check(TokenKind::RBrace)) {
        if (!check(TokenKind::StringLit)) {
            diag_.report_error(peek().span, "expected a string literal with a line of assembly");
            return std::nullopt;
        }
        fn.asm_lines.push_back(advance().str_val);
        if (!expect(TokenKind::Semicolon, "expected newline or ';' after a line of assembly")) return std::nullopt;
        consume_semicolons();
    }
    advance();
    expect_semicolon_or_rbrace();
    fn.span = SourceSpan{start, prev().span.end};
    return fn;
}

std::optional<FuncDecl> Parser::parse_func_decl(bool is_public, bool is_extern, bool is_intrinsic, SourceLoc start) {
    FuncDecl fn;
    fn.is_public = is_public;
    fn.is_extern = is_extern;
    fn.is_intrinsic = is_intrinsic;

    if (match(TokenKind::LParen)) {
        if (is_extern) {
            diag_.report_error(prev().span, "extern functions cannot have a receiver");
        } else if (is_intrinsic) {
            diag_.report_error(prev().span, "intrinsic functions cannot have a receiver");
        }
        SourceLoc r_start = prev().span.start;
        if (!check(TokenKind::Ident)) {
            diag_.report_error(peek().span, "expected receiver name");
            return std::nullopt;
        }
        const Token& r_name = advance();
        auto r_type = parse_type();
        if (!r_type) return std::nullopt;
        if (!expect(TokenKind::RParen, "expected ')' after receiver")) {
            return std::nullopt;
        }
        fn.receiver = Receiver{SourceSpan{r_start, prev().span.end}, r_name.lexeme, std::move(r_type), r_name.span};
    }

    if (!check(TokenKind::Ident) && !check(TokenKind::KwMap)) {
        diag_.report_error(peek().span, "expected function name");
        return std::nullopt;
    }
    fn.name = advance().lexeme;
    if (check(TokenKind::Lt)) {
        if (is_extern) {
            diag_.report_error(peek().span, "extern functions cannot be generic");
        }
        fn.type_params = parse_type_param_list();
    }
    fn.params = parse_param_list();

    if (check(TokenKind::LBrace) || check(TokenKind::Semicolon) || at_end()) {
        diag_.report_error(peek().span, "expected return type (use 'void' for no return value)");
        return std::nullopt;
    }
    fn.return_type = parse_return_types();
    if (!fn.return_type) {
        if (!diag_.has_errors()) {
            diag_.report_error(peek().span, "expected return type (use 'void' for no return value)");
        }
        return std::nullopt;
    }

    if (is_extern && check(TokenKind::LBrace)) {
        fn.is_extern = false;
        fn.is_exported = true;
    }
    if (fn.is_extern || is_intrinsic) {
        if (check(TokenKind::LBrace)) {
            diag_.report_error(peek().span, "intrinsic function cannot have a body");
            return std::nullopt;
        }
        expect(TokenKind::Semicolon,
               is_extern ? "expected newline or ';' after extern declaration"
                         : "expected newline or ';' after intrinsic declaration");
    } else {
        if (!check(TokenKind::LBrace)) {
            diag_.report_error(peek().span, "expected '{' for function body");
            return std::nullopt;
        }
        fn.body = parse_block();
        if (!fn.body) return std::nullopt;
        expect_semicolon_or_rbrace();
    }

    fn.span = SourceSpan{start, prev().span.end};
    return fn;
}

std::optional<Decl> Parser::parse_type_decl(bool is_public, bool is_attr,
                                              std::vector<AttrSpec> attrs, SourceLoc start) {
    if (!check(TokenKind::Ident)) {
        diag_.report_error(peek().span, "expected type name");
        return std::nullopt;
    }
    std::string name = advance().lexeme;
    std::vector<TypeParam> type_params;
    if (check(TokenKind::Lt)) {
        type_params = parse_type_param_list();
    }

    if (match(TokenKind::KwStruct)) {
        auto st = parse_struct_decl(is_public, is_attr, std::move(name), std::move(type_params),
                                    std::move(attrs), start);
        if (!st) return std::nullopt;
        SourceSpan span = st->span;
        return Decl{span, std::move(*st)};
    }
    if (match(TokenKind::KwInterface)) {
        if (is_attr) {
            diag_.report_error(start, "'attr' cannot be used on interface declarations");
        }
        if (!attrs.empty()) {
            diag_.report_error(attrs[0].span, kAttrTargets);
        }
        auto iface = parse_interface_decl(is_public, std::move(name), std::move(type_params), start);
        if (!iface) return std::nullopt;
        SourceSpan span = iface->span;
        return Decl{span, std::move(*iface)};
    }

    // `enum` is a keyword only here, after a type name.
    if (check(TokenKind::Ident) && peek().lexeme == "enum") {
        advance();
        if (is_attr) {
            diag_.report_error(start, "'attr' cannot be used on enum declarations");
        }
        auto en = parse_enum_decl(is_public, std::move(name), std::move(type_params), start);
        if (!en) return std::nullopt;
        en->attrs = std::move(attrs);
        SourceSpan span = en->span;
        return Decl{span, std::move(*en)};
    }

    if (match(TokenKind::Assign)) {
        if (is_attr) {
            diag_.report_error(start, "'attr' cannot be used on type alias declarations");
        }
        auto target = parse_type();
        if (!target) return std::nullopt;
        expect(TokenKind::Semicolon, "expected newline or ';' after type alias declaration");
        SourceSpan span{start, prev().span.end};
        return Decl{span, TypeAliasDecl{span, is_public, std::move(name), std::move(type_params), std::move(target),
                                        std::move(attrs)}};
    }

    diag_.report_error(peek().span,
                       std::format("expected 'struct', 'interface', 'enum' or '=' after type name; got '{}'",
                                   token_kind_name(peek().kind)));
    return std::nullopt;
}

std::optional<StructDecl> Parser::parse_struct_decl(bool is_public, bool is_attr, std::string name,
                                                    std::vector<TypeParam> type_params,
                                                    std::vector<AttrSpec> attrs, SourceLoc start) {
    StructDecl st;
    st.is_public = is_public;
    st.is_attr = is_attr;
    st.name = std::move(name);
    st.type_params = std::move(type_params);
    st.attrs = std::move(attrs);

    if (!expect(TokenKind::LBrace, "expected '{' in struct declaration")) {
        return std::nullopt;
    }
    mark(SyntaxRole::Block);
    consume_semicolons();

    while (!at_end() && !check(TokenKind::RBrace)) {
        auto f_attrs = parse_attrs();
        if (check(TokenKind::RBrace)) {
            if (!f_attrs.empty()) {
                diag_.report_error(f_attrs[0].span, "dangling attribute at end of struct");
            }
            break;
        }
        SourceLoc f_start = peek().span.start;
        bool f_public = match(TokenKind::KwPub);
        if (!check(TokenKind::Ident)) {
            diag_.report_error(peek().span, "expected field name");
            return std::nullopt;
        }
        std::string f_name = advance().lexeme;
        auto f_type = parse_type();
        if (!f_type) return std::nullopt;
        st.fields.push_back(StructField{
            SourceSpan{f_start, prev().span.end},
            f_public,
            std::move(f_name),
            std::move(f_type),
            std::move(f_attrs),
        });
        if (!expect_semicolon_or_rbrace()) {
            return std::nullopt;
        }
    }

    expect(TokenKind::RBrace, "expected '}' closing struct");
    expect_semicolon_or_rbrace();
    st.span = SourceSpan{start, prev().span.end};
    return st;
}

std::optional<EnumDecl> Parser::parse_enum_decl(bool is_public, std::string name,
                                               std::vector<TypeParam> type_params, SourceLoc start) {
    EnumDecl en;
    en.is_public = is_public;
    en.name = std::move(name);
    en.type_params = std::move(type_params);
    if (!check(TokenKind::LBrace)) {
        en.backing = parse_type();
        if (!en.backing) return std::nullopt;
    }
    if (!expect(TokenKind::LBrace, "expected '{' in enum declaration")) {
        return std::nullopt;
    }
    mark(SyntaxRole::Block);
    consume_semicolons();

    while (!at_end() && !check(TokenKind::RBrace)) {
        SourceLoc v_start = peek().span.start;
        if (!check(TokenKind::Ident)) {
            diag_.report_error(peek().span, "expected enum variant name");
            return std::nullopt;
        }
        EnumVariant variant;
        variant.name = advance().lexeme;
        if (match(TokenKind::LParen)) {
            mark(SyntaxRole::AttachedParen);
            variant.payload = parse_type();
            if (!variant.payload) return std::nullopt;
            if (!expect(TokenKind::RParen, "expected ')' after enum variant payload type")) {
                return std::nullopt;
            }
        }
        if (match(TokenKind::Assign)) {
            variant.value = parse_expr();
            if (!variant.value) return std::nullopt;
        }
        variant.span = SourceSpan{v_start, prev().span.end};
        en.variants.push_back(std::move(variant));
        if (match(TokenKind::Comma)) {
            consume_semicolons();
            continue;
        }
        if (!expect_semicolon_or_rbrace()) {
            return std::nullopt;
        }
    }

    expect(TokenKind::RBrace, "expected '}' closing enum");
    expect_semicolon_or_rbrace();
    en.span = SourceSpan{start, prev().span.end};
    return en;
}

std::optional<InterfaceDecl> Parser::parse_interface_decl(bool is_public, std::string name,
                                                          std::vector<TypeParam> type_params, SourceLoc start) {
    InterfaceDecl iface;
    iface.is_public = is_public;
    iface.name = std::move(name);
    iface.type_params = std::move(type_params);

    if (!expect(TokenKind::LBrace, "expected '{' in interface declaration")) {
        return std::nullopt;
    }
    mark(SyntaxRole::Block);
    consume_semicolons();

    while (!at_end() && !check(TokenKind::RBrace)) {
        SourceLoc m_start = peek().span.start;
        if (!check(TokenKind::Ident)) {
            diag_.report_error(peek().span, "expected method name");
            return std::nullopt;
        }
        std::string m_name = advance().lexeme;
        auto params = parse_param_list();
        if (check(TokenKind::Semicolon) || check(TokenKind::RBrace) || at_end()) {
            diag_.report_error(peek().span, "expected method return type (use 'void' for no return value)");
            return std::nullopt;
        }
        std::unique_ptr<TypeExpr> ret_ty = parse_return_types();
        if (!ret_ty) {
            if (!diag_.has_errors()) {
                diag_.report_error(peek().span, "expected method return type (use 'void' for no return value)");
            }
            return std::nullopt;
        }
        iface.methods.push_back(InterfaceMethod{
            SourceSpan{m_start, prev().span.end},
            std::move(m_name),
            std::move(params),
            std::move(ret_ty),
        });
        if (!expect_semicolon_or_rbrace()) {
            return std::nullopt;
        }
    }

    expect(TokenKind::RBrace, "expected '}' closing interface");
    expect_semicolon_or_rbrace();
    iface.span = SourceSpan{start, prev().span.end};
    return iface;
}

std::optional<VarDecl> Parser::parse_top_var_decl(bool is_public, SourceLoc start) {
    VarDecl v;
    v.is_public = is_public;
    if (!check(TokenKind::Ident)) {
        diag_.report_error(peek().span, "expected variable name");
        return std::nullopt;
    }
    v.name = advance().lexeme;
    if (!check(TokenKind::Assign)) {
        v.type = parse_type();
    }
    if (match(TokenKind::Assign)) {
        v.init = parse_expr();
        if (!v.init) return std::nullopt;
    }
    if (!v.type && !v.init) {
        diag_.report_error(peek().span, "var declaration requires a type or initializer");
        return std::nullopt;
    }
    expect(TokenKind::Semicolon, "expected newline or ';' after var declaration");
    v.span = SourceSpan{start, prev().span.end};
    return v;
}

std::optional<ConstDecl> Parser::parse_top_const_decl(bool is_public, SourceLoc start) {
    ConstDecl c;
    c.is_public = is_public;
    if (!check(TokenKind::Ident)) {
        diag_.report_error(peek().span, "expected constant name");
        return std::nullopt;
    }
    c.name = advance().lexeme;
    if (!check(TokenKind::Assign)) {
        c.type = parse_type();
    }
    if (!expect(TokenKind::Assign, "expected '=' in const declaration")) {
        return std::nullopt;
    }
    c.init = parse_expr();
    if (!c.init) return std::nullopt;
    expect(TokenKind::Semicolon, "expected newline or ';' after const declaration");
    c.span = SourceSpan{start, prev().span.end};
    return c;
}

} // namespace baf_lang
