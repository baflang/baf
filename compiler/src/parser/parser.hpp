#pragma once

#include "ast/ast.hpp"
#include "diag/diagnostic.hpp"
#include "lexer/token.hpp"

#include <expected>
#include <optional>
#include <span>
#include <string>

namespace baf_lang {

// Optional token annotations for source formatting, where punctuation alone
// cannot distinguish constructs such as generic arguments and comparisons.
enum class SyntaxRole {
    None,
    Block,
    SwitchBlock,
    ClauseBlock,
    List,
    AttachedList,
    GenericList,
    GenericClose,
    Literal,
    AttachedLiteral,
    AttachedParen,
    TypeBracketClose,
    IndexBracket,
    SliceColon,
    Prefix,
    HeaderSemicolon,
    CaseStart,
    CaseColon,
    AttributeEnd,
    VariantDot, // the `.` of `.name`, which is spaced like the start of an operand
};

class Parser {
public:
    Parser(std::span<const Token> tokens, DiagnosticEngine& diag,
           std::span<SyntaxRole> syntax = {});

    [[nodiscard]] std::expected<File, std::string> parse_file();

private:
    const Token& peek(size_t ahead = 0) const noexcept;
    const Token& prev() const noexcept;
    bool check(TokenKind k) const noexcept;
    bool match(TokenKind k) noexcept;
    bool at_end() const noexcept;
    const Token& advance() noexcept;
    bool expect(TokenKind k, std::string_view msg);
    bool check_gt() const noexcept;
    bool match_gt() noexcept;
    bool expect_gt(std::string_view msg);
    void mark(SyntaxRole role) noexcept;
    void consume_semicolons() noexcept;
    bool expect_semicolon_or_rbrace();
    void synchronize_decl() noexcept;

    // Imports & Declarations
    void parse_import_decl(std::vector<ImportSpec>& imports);
    std::optional<ImportSpec> parse_import_spec();
    std::optional<Decl> parse_top_decl();
    std::vector<AttrSpec> parse_attrs();
    // Parses the arguments of a call to callee, after its '('.
    std::unique_ptr<Expr> parse_call_args(std::unique_ptr<Expr> callee);
    std::optional<FuncDecl> parse_asm_func_decl(bool is_public, SourceLoc start);
    std::optional<FuncDecl> parse_func_decl(bool is_public, bool is_extern, bool is_intrinsic, SourceLoc start);
    std::optional<Decl> parse_type_decl(bool is_public, bool is_attr, std::vector<AttrSpec> attrs, SourceLoc start);
    std::optional<StructDecl> parse_struct_decl(bool is_public, bool is_attr, std::string name,
                                                std::vector<TypeParam> type_params,
                                                std::vector<AttrSpec> attrs, SourceLoc start);
    std::optional<InterfaceDecl> parse_interface_decl(bool is_public, std::string name,
                                                      std::vector<TypeParam> type_params, SourceLoc start);
    std::optional<EnumDecl> parse_enum_decl(bool is_public, std::string name,
                                            std::vector<TypeParam> type_params, SourceLoc start);
    std::optional<VarDecl> parse_top_var_decl(bool is_public, SourceLoc start);
    std::optional<ConstDecl> parse_top_const_decl(bool is_public, SourceLoc start);
    std::vector<TypeParam> parse_type_param_list();
    std::vector<std::unique_ptr<TypeExpr>> parse_type_arg_list();
    std::vector<Param> parse_param_list();

    // Types
    static bool can_start_type(TokenKind k) noexcept;
    std::unique_ptr<TypeExpr> parse_type();
    std::shared_ptr<Expr> parse_array_len();
    std::unique_ptr<TypeExpr> parse_return_types();
    static std::unique_ptr<TypeExpr> clone_type_expr(const TypeExpr* t);

    // Statements
    std::unique_ptr<BlockStmt> parse_block();
    std::unique_ptr<Stmt> parse_stmt();
    std::unique_ptr<Stmt> parse_simple_stmt(bool allow_short_decl);
    std::unique_ptr<Stmt> parse_if_stmt();
    std::unique_ptr<Stmt> parse_for_stmt(bool is_try = false);
    std::unique_ptr<Stmt> parse_switch_stmt();
    std::unique_ptr<Stmt> parse_type_switch_stmt(SourceLoc start);
    bool looks_like_comptime_switch_clause(size_t idx) const noexcept;
    bool parse_switch_clauses(std::vector<SwitchClauseVariant>& out);
    std::unique_ptr<ComptimeSwitchIf> parse_comptime_switch_if();
    // Parses `name := range fields_of<T>()`, or another compile-time range, setting var to the name.
    std::optional<ComptimeRange> parse_comptime_range(std::string& var);
    std::unique_ptr<ComptimeSwitchFor> parse_comptime_switch_for();
    std::unique_ptr<Stmt> parse_comptime_if_stmt();
    std::unique_ptr<Stmt> parse_comptime_for_stmt();

    // Expressions (Pratt parser)
    bool looks_like_generic_args() const noexcept;
    std::optional<size_t> skip_type_tokens(size_t idx) const noexcept;
    std::optional<size_t> skip_return_type_tokens(size_t idx) const noexcept;
    bool looks_like_arrow_closure() const noexcept;
    std::vector<Param> parse_arrow_param_list();
    std::unique_ptr<Expr> parse_arrow_closure();
    std::unique_ptr<Expr> parse_expr(int min_prec = 1);
    std::unique_ptr<Expr> parse_unary();
    std::unique_ptr<Expr> parse_postfix();
    std::unique_ptr<Expr> parse_primary();
    std::unique_ptr<Expr> parse_struct_lit(std::string pkg_alias, std::string name,
                                           std::vector<std::unique_ptr<TypeExpr>> type_args, SourceLoc start);
    std::unique_ptr<Expr> parse_slice_lit(std::unique_ptr<TypeExpr> elem_type, SourceLoc start);
    std::unique_ptr<Expr> parse_array_lit(std::unique_ptr<TypeExpr> type, SourceLoc start);
    std::unique_ptr<Expr> parse_map_lit(std::unique_ptr<TypeExpr> key_type,
                                        std::unique_ptr<TypeExpr> val_type,
                                        SourceLoc start);

    static int binary_precedence(TokenKind k) noexcept;
    static bool is_assign_op(TokenKind k) noexcept;

    std::span<const Token> tokens_;
    DiagnosticEngine& diag_;
    std::span<SyntaxRole> syntax_;
    size_t pos_ = 0;
    int pending_gt_ = 0;
    bool allow_struct_lit_ = true;
    // While parsing the cases of a `switch type`: the hidden variable that
    // holds its value, and the name its cases bind (empty for none).
    struct TypeSwitchContext {
        std::string value_name;
        std::string bind_name;
        SourceSpan bind_span{};
    };
    std::optional<TypeSwitchContext> type_switch_;
    uint64_t type_switch_count_ = 0;
    // In a value switch with a tag: the hidden variable that holds the tag when a
    // case binds an enum payload, `case .name(v):`, and whether one does.
    struct EnumSwitchContext {
        std::string value_name;
        bool used = false;
    };
    std::optional<EnumSwitchContext> enum_switch_;
    uint64_t enum_switch_count_ = 0;
};

} // namespace baf_lang
