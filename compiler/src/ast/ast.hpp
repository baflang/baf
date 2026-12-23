#pragma once

#include "diag/diagnostic.hpp"
#include "lexer/token.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace baf_lang {

struct TypeExpr;
struct Expr;
struct Stmt;
struct BlockStmt;

// --- Type Expressions ---

struct TypeParam {
    SourceSpan span{};
    std::string name;
    std::unique_ptr<TypeExpr> constraint; // optional, e.g. comparable / any / interface
};

struct NamedTypeExpr {
    std::string pkg_alias; // empty if local/builtin
    std::string name;
    std::vector<std::unique_ptr<TypeExpr>> type_args;
};

struct PointerTypeExpr {
    std::unique_ptr<TypeExpr> elem;
};

struct SliceTypeExpr {
    std::unique_ptr<TypeExpr> elem;
};

// [len]elem. Expr is incomplete here, so the length is held by a shared_ptr,
// whose deleter does not need the complete type where TypeExpr is destroyed.
struct ArrayTypeExpr {
    std::shared_ptr<Expr> len;
    std::unique_ptr<TypeExpr> elem;
};

struct MapTypeExpr {
    std::unique_ptr<TypeExpr> key;
    std::unique_ptr<TypeExpr> val;
};

struct FuncTypeExpr {
    std::vector<std::unique_ptr<TypeExpr>> params;
    std::unique_ptr<TypeExpr> return_type; // nullable => void; may be TupleTypeExpr
    bool is_variadic = false; // the last parameter is written `...T`
};

struct TupleTypeExpr {
    std::vector<std::unique_ptr<TypeExpr>> elems;
};

using TypeExprVariant = std::variant<
    NamedTypeExpr,
    PointerTypeExpr,
    SliceTypeExpr,
    ArrayTypeExpr,
    MapTypeExpr,
    FuncTypeExpr,
    TupleTypeExpr
>;

struct TypeExpr {
    SourceSpan span{};
    TypeExprVariant node;
};

// --- Expressions ---

struct IntLitExpr {
    uint64_t value = 0;
    bool is_char = false;
};

struct FloatLitExpr {
    double value = 0.0;
};

struct BoolLitExpr {
    bool value = false;
};

struct StringLitExpr {
    std::string value;
};

struct NilExpr {};

struct IdentExpr {
    std::string name;
};

struct UnaryExpr {
    TokenKind op{};
    std::unique_ptr<Expr> operand;
};

struct BinaryExpr {
    TokenKind op{};
    std::unique_ptr<Expr> lhs;
    std::unique_ptr<Expr> rhs;
};

struct CallExpr {
    std::unique_ptr<Expr> callee;
    // Sema packs the trailing arguments of a call to a variadic function into
    // one slice argument in place, so later passes see an ordinary call.
    mutable std::vector<std::unique_ptr<Expr>> args;
    // The last argument was written `...xs` and passes a slice as the variadic parameter.
    bool spread = false;
    // Sema replaced the variadic arguments with one slice literal, or with nil when there were none.
    mutable bool packed = false;
};

struct FieldExpr {
    std::unique_ptr<Expr> base;
    std::string field;
};

struct StructLitField {
    SourceSpan span{};
    std::optional<std::string> name;
    std::unique_ptr<Expr> value;
};

struct StructLitExpr {
    std::string pkg_alias;
    std::string type_name;
    std::vector<std::unique_ptr<TypeExpr>> type_args;
    std::vector<StructLitField> fields;
};

struct SliceLitExpr {
    std::unique_ptr<TypeExpr> elem_type;
    std::vector<std::unique_ptr<Expr>> elems;
};

// [N]T{...}. type is an ArrayTypeExpr.
struct ArrayLitExpr {
    std::unique_ptr<TypeExpr> type;
    std::vector<std::unique_ptr<Expr>> elems;
};

struct SliceConvExpr {
    std::unique_ptr<TypeExpr> elem_type;
    std::unique_ptr<Expr> arg;
};

struct MapLitEntry {
    SourceSpan span{};
    std::unique_ptr<Expr> key;
    std::unique_ptr<Expr> val;
};

struct MapLitExpr {
    std::unique_ptr<TypeExpr> key_type;
    std::unique_ptr<TypeExpr> val_type;
    std::vector<MapLitEntry> entries;
};

struct NewExpr {
    std::unique_ptr<TypeExpr> type;
};

struct MakeExpr {
    std::unique_ptr<TypeExpr> type;
    std::vector<std::unique_ptr<Expr>> args;
};

struct IndexExpr {
    std::unique_ptr<Expr> base;
    std::unique_ptr<Expr> index;
};

struct SliceExpr {
    std::unique_ptr<Expr> base;
    std::unique_ptr<Expr> low;  // nullable
    std::unique_ptr<Expr> high; // nullable
};

struct Param {
    SourceSpan span{};
    std::string name;
    std::unique_ptr<TypeExpr> type;
    bool is_variadic = false;
};

struct FuncLitExpr {
    std::vector<Param> params;
    std::unique_ptr<TypeExpr> return_type; // nullable => inferred or void
    std::unique_ptr<BlockStmt> body;       // non-null for `{ ... }` block body
    std::unique_ptr<Expr> body_expr;       // non-null for single-expression body
    SourceSpan arrow_span;
};

// `.name`: a variant of the enum type the context expects.
struct DotIdentExpr {
    std::string name;
};

struct GenericInstExpr {
    std::unique_ptr<Expr> target; // IdentExpr or FieldExpr
    std::vector<std::unique_ptr<TypeExpr>> type_args;
};

struct TryExpr {
    std::unique_ptr<Expr> operand;
};

struct CatchExpr {
    std::unique_ptr<Expr> lhs;
    std::unique_ptr<BlockStmt> handler;
    std::string err_binding;
    SourceSpan binding_span{};
};

struct OrExpr {
    std::unique_ptr<Expr> lhs;
    std::unique_ptr<Expr> fallback_expr;
    std::unique_ptr<BlockStmt> fallback_block;
};

using ExprVariant = std::variant<
    IntLitExpr,
    FloatLitExpr,
    BoolLitExpr,
    StringLitExpr,
    NilExpr,
    IdentExpr,
    UnaryExpr,
    BinaryExpr,
    CallExpr,
    FieldExpr,
    StructLitExpr,
    SliceLitExpr,
    ArrayLitExpr,
    SliceConvExpr,
    MapLitExpr,
    NewExpr,
    MakeExpr,
    IndexExpr,
    SliceExpr,
    FuncLitExpr,
    DotIdentExpr,
    GenericInstExpr,
    TryExpr,
    CatchExpr,
    OrExpr
>;

struct Expr {
    SourceSpan span{};
    ExprVariant node;
};

// --- Statements ---

struct BlockStmt {
    SourceSpan span{};
    std::vector<std::unique_ptr<Stmt>> stmts;
};

struct VarStmt {
    std::string name;
    std::unique_ptr<TypeExpr> type; // nullable if init is present
    std::unique_ptr<Expr> init;     // nullable if type is present
    SourceSpan name_span{};
};

struct ConstStmt {
    std::string name;
    std::unique_ptr<TypeExpr> type; // nullable
    std::unique_ptr<Expr> init;
    SourceSpan name_span{};
};

struct ShortVarStmt {
    std::string name;
    std::unique_ptr<Expr> init;
    SourceSpan name_span{};
};

struct CommaOkStmt {
    std::string val_name;
    std::string ok_name;
    bool is_short_decl = false;
    std::unique_ptr<Expr> map_expr;
    std::unique_ptr<Expr> key_expr;
    SourceSpan val_span{};
    SourceSpan ok_span{};
};

struct AssignStmt {
    TokenKind op{}; // Assign, PlusAssign, MinusAssign, StarAssign, SlashAssign, PercentAssign,
                    // AmpAssign, PipeAssign, CaretAssign, ShlAssign, ShrAssign
    std::unique_ptr<Expr> target;
    std::unique_ptr<Expr> value;
};

struct IncDecStmt {
    TokenKind op{}; // PlusPlus or MinusMinus
    std::unique_ptr<Expr> target;
};

struct IfStmt {
    std::unique_ptr<Stmt> init;      // nullable
    std::unique_ptr<Expr> cond;
    std::unique_ptr<BlockStmt> then_block;
    std::unique_ptr<Stmt> else_stmt; // nullable (BlockStmt or IfStmt)
};

struct ForStmt {
    std::unique_ptr<Stmt> init;      // nullable
    std::unique_ptr<Expr> cond;      // nullable
    std::unique_ptr<Stmt> post;      // nullable
    std::unique_ptr<BlockStmt> body;
};

struct ForRangeStmt {
    std::string key_name;
    std::optional<std::string> val_name;
    std::unique_ptr<Expr> iterable;
    std::unique_ptr<BlockStmt> body;
    bool has_key = false;
    bool is_try = false; // `try for`: propagates the push iterator's error
    SourceSpan key_span{};
    SourceSpan val_span{};
};

struct ReturnStmt {
    std::vector<std::unique_ptr<Expr>> values;
};

struct MultiAssignStmt {
    bool is_short_decl = false;
    std::vector<std::unique_ptr<Expr>> targets;
    std::vector<std::unique_ptr<Expr>> values;
};

struct DeferStmt {
    std::unique_ptr<Expr> call;
};

struct ComptimeSwitchIf;
struct ComptimeSwitchFor;

struct SwitchCase {
    SourceSpan span{};
    bool is_default = false;
    std::vector<std::unique_ptr<Expr>> exprs;
    std::vector<std::unique_ptr<Stmt>> body;
    // In a `switch type`, the types the case lists, and whether it lists `nil`.
    std::vector<std::unique_ptr<TypeExpr>> types;
    bool has_nil = false;
    // The first statement of body declares the switch's bound variable.
    bool binds = false;
};

using SwitchClauseVariant = std::variant<
    SwitchCase,
    std::unique_ptr<ComptimeSwitchIf>,
    std::unique_ptr<ComptimeSwitchFor>
>;

struct ComptimeSwitchIf {
    SourceSpan span{};
    std::unique_ptr<Expr> cond;
    std::vector<SwitchClauseVariant> then_clauses;
    std::vector<SwitchClauseVariant> else_clauses;
};

// What a `comptime for` unrolls over.
struct ComptimeRange {
    enum class Kind {
        Fields,     // fields_of<T>()
        Variants,   // variants_of<T>()
        TypeAttrs,  // attrs_of<T>()
        FieldAttrs, // f.attrs()
    };
    Kind kind = Kind::Fields;
    SourceSpan span{};
    std::unique_ptr<TypeExpr> target_type; // null for FieldAttrs
    std::string field;                     // for FieldAttrs: the compile-time field `f`
};

struct ComptimeSwitchFor {
    SourceSpan span{};
    std::string var;
    ComptimeRange range;
    std::vector<SwitchClauseVariant> body_clauses;
};

struct SwitchStmt {
    std::unique_ptr<Stmt> init;  // nullable
    std::unique_ptr<Expr> tag;   // nullable (tagless switch)
    std::vector<SwitchClauseVariant> clauses;
    // `switch type`: cases list types that the tag's dynamic type is tested against.
    bool is_type_switch = false;
};

struct BreakStmt {};
struct ContinueStmt {};

struct ComptimeIfStmt {
    std::unique_ptr<Expr> cond;
    std::unique_ptr<BlockStmt> then_block;
    std::unique_ptr<Stmt> else_stmt; // nullable (BlockStmt or ComptimeIfStmt)
};

struct ComptimeForStmt {
    std::string var;
    ComptimeRange range;
    std::unique_ptr<BlockStmt> body;
};

struct ExprStmt {
    std::unique_ptr<Expr> expr;
};

using StmtVariant = std::variant<
    std::unique_ptr<BlockStmt>,
    VarStmt,
    ConstStmt,
    ShortVarStmt,
    CommaOkStmt,
    MultiAssignStmt,
    AssignStmt,
    IncDecStmt,
    IfStmt,
    ForStmt,
    ForRangeStmt,
    SwitchStmt,
    DeferStmt,
    ReturnStmt,
    BreakStmt,
    ContinueStmt,
    ComptimeIfStmt,
    ComptimeForStmt,
    ExprStmt
>;

struct Stmt {
    SourceSpan span{};
    StmtVariant node;
};

// --- Declarations ---

struct ImportSpec {
    SourceSpan span{};
    std::optional<std::string> alias;
    std::string path;
};

struct Receiver {
    SourceSpan span{};
    std::string name;
    std::unique_ptr<TypeExpr> type;
    SourceSpan name_span{};
};

struct AttrSpec {
    SourceSpan span{};
    std::unique_ptr<Expr> value; // StructLitExpr, or a CallExpr of an attribute function
};

struct FuncDecl {
    SourceSpan span{};
    bool is_public = false;
    bool is_extern = false;
    bool is_intrinsic = false;
    bool is_exported = false; // an extern function with a body, which defines the symbol
    bool is_runtime = false; // never allocates or pauses for the collector
    bool is_asm = false; // `asm fn`: also extern and runtime, and defined by asm_lines
    bool is_attr = false; // `attr fn`: runs at compile time where `@name(...)` calls it
    std::optional<Receiver> receiver;
    std::string name;
    std::vector<TypeParam> type_params;
    std::vector<Param> params;
    std::unique_ptr<TypeExpr> return_type; // nullable => void
    std::unique_ptr<BlockStmt> body;       // nullable when extern, intrinsic or asm
    std::string library;                   // of `extern "library" fn`, which another linked library defines
    std::vector<std::string> asm_lines;
    std::vector<AttrSpec> attrs;
};

struct StructField {
    SourceSpan span{};
    bool is_public = false;
    std::string name;
    std::unique_ptr<TypeExpr> type;
    std::vector<AttrSpec> attrs;
};

struct StructDecl {
    SourceSpan span{};
    bool is_public = false;
    bool is_attr = false;
    std::string name;
    std::vector<TypeParam> type_params;
    std::vector<StructField> fields;
    std::vector<AttrSpec> attrs;
};

struct InterfaceMethod {
    SourceSpan span{};
    std::string name;
    std::vector<Param> params;
    std::unique_ptr<TypeExpr> return_type; // nullable => void
};

struct InterfaceDecl {
    SourceSpan span{};
    bool is_public = false;
    std::string name;
    std::vector<TypeParam> type_params;
    std::vector<InterfaceMethod> methods;
};

struct VarDecl {
    SourceSpan span{};
    bool is_public = false;
    std::string name;
    std::unique_ptr<TypeExpr> type;
    std::unique_ptr<Expr> init;
};

struct ConstDecl {
    SourceSpan span{};
    bool is_public = false;
    std::string name;
    std::unique_ptr<TypeExpr> type;
    std::unique_ptr<Expr> init;
};

struct EnumVariant {
    SourceSpan span{};
    std::string name;
    std::unique_ptr<Expr> value;       // nullable: the previous variant's value plus one
    std::unique_ptr<TypeExpr> payload; // nullable: `name(T)` carries a value of type T
};

struct EnumDecl {
    SourceSpan span{};
    bool is_public = false;
    std::string name;
    std::vector<TypeParam> type_params;
    std::unique_ptr<TypeExpr> backing; // nullable: the smallest unsigned type that fits
    std::vector<EnumVariant> variants;
    std::vector<AttrSpec> attrs;
};

struct TypeAliasDecl {
    SourceSpan span{};
    bool is_public = false;
    std::string name;
    std::vector<TypeParam> type_params;
    std::unique_ptr<TypeExpr> target;
    std::vector<AttrSpec> attrs;
};

using DeclVariant = std::variant<FuncDecl, StructDecl, InterfaceDecl, VarDecl, ConstDecl, EnumDecl, TypeAliasDecl>;

struct Decl {
    SourceSpan span{};
    DeclVariant node;
};

struct File {
    std::vector<ImportSpec> imports;
    std::vector<Decl> decls;
};

} // namespace baf_lang
