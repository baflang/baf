#pragma once

#include "ast/ast.hpp"
#include "diag/diagnostic.hpp"
#include "driver/loader.hpp"
#include "sema/type.hpp"

#include <expected>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <set>
#include <unordered_set>
#include <utility>
#include <vector>

namespace baf_lang {

// Code generation hints from the attributes of std/hint.
struct FuncHints {
    bool cold = false;
    bool no_inline = false;
    bool preserve_most = false;
    bool no_split_stack = false; // from @runtime.NoSplitStack
    bool no_builtins = false;    // from @runtime.NoBuiltins
    bool no_escape = false;      // from @unsafe.NoEscape
    std::string target_features;  // from @simd.Target, such as "+aes,+ssse3"
};

struct FuncSig {
    size_t pkg_id = 0;
    const FuncDecl* decl = nullptr;
    std::string name;
    bool is_public = false;
    bool is_extern = false;
    bool is_intrinsic = false;
    bool is_variadic = false;
    const Type* receiver_type = nullptr; // non-null for methods
    std::vector<const Type*> params;
    const Type* return_type = nullptr;
    std::vector<const Type*> type_args; // for instances of generic functions
    FuncHints hints;                    // from std/hint attributes
    bool track_caller = false;          // from @source.TrackCaller: takes its call's location as a hidden last argument
    std::string_view source_file;
};

struct GlobalSymbol {
    size_t pkg_id = 0;
    std::string name;
    const Type* type = nullptr;
    bool is_public = false;
    bool is_const = false;
};

// Memory orderings, with the values of the constants in std/atomic.
enum class AtomicOrdering : int64_t { Relaxed, Acquire, Release, AcquireRelease, SequentiallyConsistent };

struct ResolvedCall {
    enum class Kind {
        DirectFunc,
        Method,
        InterfaceCall,
        BuiltinLen,
        BuiltinCap,
        BuiltinAppend,
        BuiltinGrow,
        BuiltinShrink,
        BuiltinDelete,
        BuiltinCopy,
        BuiltinUnbox,
        BuiltinPanic,
        BuiltinFmtPrintf,
        BuiltinFmtSprintf,
        IntrinsicSqrtF64,
        IntrinsicSyscall1,
        IntrinsicSyscall3,
        IntrinsicSyscall6,
        IntrinsicStrDataAddr,
        IntrinsicSliceDataAddr,
        IntrinsicStrFromBytes,
        IntrinsicTaskStart,
        IntrinsicSizeOf,
        IntrinsicAlignOf,
        IntrinsicRefAddr,
        IntrinsicRawLoad,
        IntrinsicRawStore,
        IntrinsicRawLoadUnaligned,
        IntrinsicRawStoreUnaligned,
        IntrinsicBitCast,
        IntrinsicRefFrom,
        IntrinsicStrFrom,
        IntrinsicSliceFrom,
        IntrinsicFuncAddr,
        IntrinsicFuncFrom,
        IntrinsicThreadWord,
        IntrinsicSetThreadWord,
        IntrinsicFrameAddress,
        IntrinsicTrap,
        IntrinsicLeadingZeros,
        IntrinsicTrailingZeros,
        IntrinsicCountOnes,
        IntrinsicSimd, // which operation is the function's name
        IntrinsicKeyBits,
        IntrinsicKeyHash,
        IntrinsicKeyEq,
        IntrinsicMulHigh,
        IntrinsicAddHigh,
        IntrinsicSecretMask,
        IntrinsicClearSecret,
        IntrinsicClearSecretValue,
        IntrinsicAtomicLoad,
        IntrinsicAtomicStore,
        IntrinsicAtomicSwap,
        IntrinsicAtomicAdd,
        IntrinsicAtomicCompareAndSwap,
        IntrinsicAtomicFence,
        IntrinsicAtomicSpinHint,
        IntrinsicLikely,
        IntrinsicUnlikely,
        IntrinsicSourceHere,
        IntrinsicSourceCaller,
        Conversion,
        EnumConstruct, // conversion_target is the enum; iface_method_index is the variant
        BuiltinEnumFrom, // conversion_target is the enum
        BuiltinEnumName, // conversion_target is the enum; receiver_auto_deref if called through *Enum
        ClosureCall,
    };
    Kind kind = Kind::DirectFunc;
    const FuncDecl* func = nullptr;
    bool receiver_auto_addr = false;
    bool receiver_auto_deref = false;
    const Type* conversion_target = nullptr;
    const Type* iface_type = nullptr;
    size_t iface_method_index = 0;
};

struct ResolvedField {
    const Type* struct_type = nullptr;
    size_t field_index = 0;
    bool auto_deref = false;
};

struct TestFuncInfo {
    size_t pkg_id = 0;
    const FuncDecl* func = nullptr;
    bool takes_t = false;
};

struct ClosureCapture {
    std::string name;
    const Type* type = nullptr;
    const void* decl_node = nullptr;
};

struct BoundMethodInfo {
    const FuncDecl* func = nullptr;
    bool auto_addr = false;
    bool auto_deref = false;
};

enum class OrKind {
    Bool,
    MapLookup,
    Ptr,
};

struct OrExprInfo {
    OrKind kind = OrKind::Bool;
    const Type* lhs_type = nullptr;
};

struct CatchExprInfo {
    const Type* lhs_type = nullptr;
    std::string err_binding;
};

struct ComptimeFieldAccess {
    const Type* struct_type = nullptr;
    size_t field_index = 0;
    bool is_ptr_access = false;
    bool auto_deref = false;
};

struct MonoStructEntry {
    size_t pkg_id = 0;
    const Type* type = nullptr;
};

struct MonoFuncEntry {
    size_t pkg_id = 0;
    std::unique_ptr<FuncDecl> decl;
};

// The functions in std/runtime that implement one map type.
struct MapFuncs {
    const FuncDecl* make = nullptr;
    const FuncDecl* init = nullptr;
    const FuncDecl* len = nullptr;
    const FuncDecl* find = nullptr;
    const FuncDecl* slot = nullptr;
    const FuncDecl* set = nullptr;
    const FuncDecl* remove = nullptr;
    const FuncDecl* grow = nullptr;
    const FuncDecl* shrink = nullptr;
    const FuncDecl* next = nullptr;
    const FuncDecl* entry = nullptr;
};

struct PackageSema {
    size_t id = 0;
    std::string name;
    std::string std_package_path;
    std::unordered_map<std::string, const Type*> named_structs;
    std::unordered_map<std::string, const Type*> named_interfaces;
    std::unordered_map<std::string, const Type*> named_enums;
    std::unordered_map<std::string, const StructDecl*> generic_structs;
    std::unordered_map<std::string, const InterfaceDecl*> generic_interfaces;
    std::unordered_map<std::string, const EnumDecl*> generic_enums;
    std::unordered_map<std::string, const TypeAliasDecl*> type_aliases;
    std::unordered_map<std::string, const TypeAliasDecl*> generic_type_aliases;
    std::unordered_map<std::string, const FuncDecl*> funcs;
    std::unordered_map<std::string, const FuncDecl*> generic_funcs;
    std::unordered_map<std::string, std::vector<const FuncDecl*>> generic_struct_methods;
    std::unordered_map<std::string, std::vector<const FuncDecl*>> generic_enum_methods;
    std::unordered_map<const void*, const std::unordered_map<std::string, size_t>*> decl_file_imports;
    std::unordered_map<std::string, GlobalSymbol> globals;
    std::unordered_map<std::string, ConstVal> const_values;
};

struct PushIterInfo {
    const Type* iter_type = nullptr;
    std::vector<ClosureCapture> captures;
    bool may_return = false;
    bool has_defer = false;
};

struct EditorHover {
    SourceSpan span;
    std::string name; // empty for a lambda arrow
    const Type* type = nullptr;
};

struct SemaResult {
    TypeRegistry types;
    std::vector<PackageSema> packages;
    std::unordered_map<const FuncDecl*, FuncSig> func_sigs;
    std::unordered_map<const Expr*, const Type*> expr_types;
    std::unordered_map<const Expr*, const Type*> iface_coercions;
    std::unordered_map<const Expr*, const Type*> any_tuple_coercions;
    std::unordered_map<const Stmt*, const Type*> stmt_types;
    std::unordered_map<const Stmt*, std::vector<const Type*>> multi_stmt_types;
    std::unordered_set<const Expr*> multi_redecl_targets;
    // The declarations of the variables that `v, ok = m[k]` assigns to; null for `_` and package-level ones.
    std::unordered_map<const Stmt*, std::pair<const void*, const void*>> comma_ok_targets;
    std::unordered_map<const VarDecl*, const Type*> global_var_types;
    std::unordered_map<const ConstDecl*, const Type*> global_const_types;
    std::unordered_map<const CallExpr*, ResolvedCall> calls;
    std::unordered_map<const FieldExpr*, ResolvedField> fields;
    std::unordered_map<const FieldExpr*, GlobalSymbol> qualified_globals;
    std::unordered_map<const Expr*, const void*> expr_var_decls; // IdentExpr* -> decl node
    std::unordered_set<const void*> escaped_vars;                 // decl nodes (Stmt*, Param*, Receiver*)
    std::unordered_map<const FuncLitExpr*, std::vector<ClosureCapture>> closure_captures;
    std::unordered_map<const FuncLitExpr*, const Type*> closure_types;
    std::unordered_map<const Stmt*, PushIterInfo> push_iters;
    std::vector<EditorHover> editor_hovers;
    std::unordered_map<const Expr*, const FuncDecl*> func_values;
    std::unordered_map<const FieldExpr*, BoundMethodInfo> bound_methods;
    std::unordered_map<const Expr*, OrExprInfo> or_exprs;
    std::unordered_map<const Expr*, CatchExprInfo> catch_exprs;
    std::vector<MonoStructEntry> mono_structs;
    std::vector<MonoStructEntry> mono_enums;
    std::vector<MonoFuncEntry> mono_funcs;
    std::unordered_map<const FuncDecl*, std::string> mono_mangled_names;
    std::unordered_map<const Type*, MapFuncs> map_funcs;
    std::unordered_map<const Expr*, ConstVal> comptime_expr_values;
    // The objects that attributes point to.
    std::vector<std::shared_ptr<const StaticObject>> static_objects;
    std::unordered_map<const Expr*, ComptimeFieldAccess> comptime_field_access;
    std::unordered_map<const Stmt*, bool> comptime_if_taken;
    std::unordered_map<const Stmt*, std::vector<std::unique_ptr<BlockStmt>>> comptime_unrolled_blocks;
    struct ResolvedSwitchCases {
        std::vector<std::unique_ptr<std::vector<SwitchClauseVariant>>> owned_clause_lists;
        std::vector<const SwitchCase*> cases;
    };
    std::unordered_map<const Stmt*, ResolvedSwitchCases> resolved_switch_cases;
    // The types each case of a `switch type` lists, in order.
    std::unordered_map<const SwitchCase*, std::vector<const Type*>> type_switch_cases;
    // A `switch type` case's binding of its one listed type: its `v := value`
    // statement, which converts the switch's value to that type.
    std::unordered_map<const Stmt*, const Type*> type_switch_bindings;
    // Value switches on an enum that list every variant and have no default.
    std::unordered_set<const Stmt*> exhaustive_switches;
    // A case's `v := <tag>` statement that binds the payload of a variant, with the enum and variant.
    std::unordered_map<const Stmt*, std::pair<const Type*, size_t>> enum_payload_bindings;
    const FuncDecl* entry_main = nullptr;
    std::vector<TestFuncInfo> test_funcs;
    const FuncDecl* benchmark_runner = nullptr;
    std::vector<const FuncDecl*> benchmark_funcs;
    bool uses_spawn = false;
    // The libraries that reachable `extern "library" fn` functions come from. Such a program
    // starts through the C library and links dynamically unless [link] static is set.
    std::vector<std::string> libraries;
    // The path that source locations show for each loaded file, keyed by its full path.
    std::unordered_map<std::string, std::string> source_paths;
};

// Clears res.uses_spawn unless code reachable from the program's entry points
// starts a task, and sets res.libraries. file_is_runtime marks the files of std/runtime.
void restrict_spawn_to_reachable(SemaResult& res, DiagnosticEngine& diag, const std::vector<const File*>& files,
                                 const std::vector<bool>& file_is_runtime);

// Passed as from_pkg_id when private methods count wherever the check is made.
inline constexpr size_t any_package_id = static_cast<size_t>(-1);

// Reports whether concrete implements iface. A private method counts only when
// the check is made from the package that declares it.
bool type_satisfies_interface(const Type* concrete, const Type* iface, const SemaResult& res,
                              size_t from_pkg_id, std::string* reason = nullptr);

class TypeChecker {
public:
    explicit TypeChecker(DiagnosticEngine& diag, std::string_view editor_file = {});

    [[nodiscard]] std::expected<SemaResult, std::string> check(const File& file, std::string_view std_package_path = {});
    [[nodiscard]] std::expected<SemaResult, std::string> check_program(const Program& prog);
    [[nodiscard]] SemaResult analyze_program(const Program& prog);

private:
    // The `switch type` whose cases are being checked, if any.
    struct TypeSwitchState {
        const Type* tag = nullptr;
        std::vector<const Type*> seen;
        bool seen_nil = false;
        std::string bind_name;
        SourceSpan bind_span{};
        bool bind_used = false;
        bool has_bind_span = false;
    };

    struct VarEntry {
        const Type* type = nullptr;
        bool is_const = false;
        const void* decl_node = nullptr;
        bool track_unused = false;
        bool used = false;
        SourceSpan span{};
        TypeSwitchState* ts_owner = nullptr;
        bool is_comptime_item = false; // an attribute bound by `comptime for`, which has no storage
    };

    using Scope = std::unordered_map<std::string, VarEntry>;

    struct ComptimeFieldBinding {
        const Type* struct_type = nullptr;
        size_t field_index = 0;
        bool is_variant = false;
    };

    // Hides every local scope, leaving only the package-level names of one package.
    class PackageScopeGuard {
    public:
        PackageScopeGuard(TypeChecker& checker, size_t pkg_id, const SemaResult& res);
        ~PackageScopeGuard();
        PackageScopeGuard(const PackageScopeGuard&) = delete;
        PackageScopeGuard& operator=(const PackageScopeGuard&) = delete;

    private:
        void swap_scopes() noexcept;

        TypeChecker& checker_;
        std::vector<Scope> scopes_;
        std::vector<std::unordered_map<std::string, ConstVal>> const_value_scopes_;
        std::vector<std::unordered_map<std::string, ComptimeFieldBinding>> comptime_field_scopes_;
    };

    struct PushIterFrame {
        const Stmt* stmt = nullptr;
        size_t scope_base = 0;
        std::vector<ClosureCapture> captures;
        std::unordered_map<const void*, size_t> capture_index;
        bool may_return = false;
        bool has_defer = false;
    };

    struct FuncScopeFrame {
        size_t scope_base = 0;
        const Type* return_type = nullptr;
        bool infer_return_type = false;
        bool saw_return = false;
        int loop_depth = 0;
        int switch_depth = 0;
        const FuncLitExpr* closure = nullptr;
        std::vector<ClosureCapture> captures;
        std::unordered_map<const void*, size_t> capture_index;
        std::vector<PushIterFrame> push_iter_frames;
    };

    struct ClosureHint {
        std::vector<const Type*> param_types;
        bool has_param_hints = false;
        const Type* return_type = nullptr;
        bool has_return_hint = false;
    };

    struct GenericMethodTemplate {
        const FuncDecl* decl = nullptr;
        size_t pkg_id = 0;
        std::unordered_map<std::string, const Type*> receiver_bindings;
    };

    struct MonoWorkItem {
        const FuncDecl* decl = nullptr;
        size_t pkg_id = 0;
        const std::unordered_map<std::string, size_t>* file_imports = nullptr;
        std::unordered_map<std::string, const Type*> type_bindings;
        std::string_view file;
    };

    // An instance of a generic struct or enum whose attributes are not evaluated yet.
    struct PendingInstanceAttrs {
        const StructDecl* struct_decl = nullptr;
        const EnumDecl* enum_decl = nullptr;
        const Type* type = nullptr;
        size_t pkg_id = 0;
        const std::unordered_map<std::string, size_t>* file_imports = nullptr;
        std::unordered_map<std::string, const Type*> type_bindings;
    };

    // What an attribute annotates.
    enum class AttrTarget { Struct, Field, Enum, Alias, Function };

    struct SourceSite {
        SourceSpan span;
        std::string_view file;
    };

    // Field types may be incomplete when a type is first named, so the check
    // for collected references runs after the whole program is declared. It
    // reports message when type holds more than max_refs of them.
    struct UntracedCheck {
        const Type* type = nullptr;
        std::string message;
        SourceSite site;
        uint64_t max_refs = 0;
    };
    struct BitCastCheck {
        const Type* to = nullptr;
        const Type* from = nullptr;
        SourceSite site;
    };

    const Type* resolve_type_expr(const TypeExpr* te, SemaResult& res);
    const Type* resolve_type_alias(size_t pkg_id, const TypeAliasDecl* decl, SourceSpan use_span, SemaResult& res);
    const Type* instantiate_generic_alias(size_t pkg_id, const std::string& name,
                                          const std::vector<const Type*>& type_args,
                                          SourceSpan span, SemaResult& res);
    // A variadic parameter `xs ...T` has type `[]T` in the function.
    const Type* resolve_param_type(const Param& param, SemaResult& res);
    std::optional<uint64_t> eval_array_len(const Expr* len, SemaResult& res);
    // Evaluates the package's constants that need no declared type, so that
    // array lengths in its declarations can use them.
    void declare_early_consts(const std::vector<const File*>& files,
                              const std::vector<const std::unordered_map<std::string, size_t>*>& imports,
                              SemaResult& res);
    const Type* instantiate_generic_struct(size_t pkg_id, const std::string& name,
                                           const std::vector<const Type*>& type_args,
                                           SourceSpan span, SemaResult& res);
    const Type* instantiate_generic_interface(size_t pkg_id, const std::string& name,
                                              const std::vector<const Type*>& type_args,
                                              SourceSpan span, SemaResult& res);
    const Type* instantiate_generic_enum(size_t pkg_id, const std::string& name,
                                         const std::vector<const Type*>& type_args,
                                         SourceSpan span, SemaResult& res);
    const FuncDecl* instantiate_generic_func(const FuncDecl* tmpl, size_t pkg_id,
                                             const std::unordered_map<std::string, size_t>* file_imports,
                                             std::unordered_map<std::string, const Type*> bindings,
                                             const std::vector<const Type*>& cache_key_args,
                                             const std::string& owner_struct_name,
                                             SourceSpan span, SemaResult& res);
    // Checks args against the constraints of the generic declaration decl. Those are resolved, and
    // the methods they need looked up, in pkg_id, the package that declares it.
    bool check_type_param_constraints(size_t pkg_id, const void* decl,
                                      const std::vector<TypeParam>& params,
                                      const std::vector<const Type*>& args,
                                      SourceSpan span, SemaResult& res);
    void drain_mono_worklist(SemaResult& res);
    void instantiate_map_funcs(const Type* map, SemaResult& res);
    void apply_packed_attr(const Type* type, SourceSpan span, const SemaResult& res);
    void mark_packed_structs(const File& file, SemaResult& res);
    void mark_packed_struct(const StructDecl& decl, StructInfo& info, const SemaResult& res);
    void check_untraced_types();
    bool infer_type_args(const std::vector<TypeParam>& tparams,
                         const std::vector<Param>& params,
                         const std::vector<const Type*>& arg_types,
                         const std::unordered_map<std::string, const Type*>& initial_bindings,
                         std::unordered_map<std::string, const Type*>& out_bindings,
                         std::vector<const Type*>& out_ordered_args,
                         SourceSpan span);
    ClosureHint build_closure_hint(const TypeExpr* pat, size_t tmpl_pkg_id,
                                   const std::unordered_map<std::string, size_t>* tmpl_imports,
                                   const std::unordered_set<std::string>& tparam_names,
                                   const std::unordered_map<std::string, const Type*>& bindings,
                                   SemaResult& res);
    bool check_and_infer_generic_call_args(const FuncDecl* tmpl, size_t tmpl_pkg_id,
                                           const std::unordered_map<std::string, size_t>* tmpl_imports,
                                           const CallExpr& call,
                                           const std::unordered_map<std::string, const Type*>& initial_bindings,
                                           std::unordered_map<std::string, const Type*>& out_bindings,
                                           std::vector<const Type*>& out_ordered_args,
                                           std::vector<bool>& out_checked,
                                           SourceSpan call_span, SemaResult& res);

    void register_package_declarations(const LoadedPackage& pkg, SemaResult& res);
    void check_struct_cycles(const LoadedPackage& pkg, SemaResult& res);
    void check_package(const LoadedPackage& pkg, SemaResult& res, bool is_root_pkg, EntryMode entry_mode);
    void check_benchmark(const FuncDecl& fn, SemaResult& res);
    void check_entry_main(const FuncDecl& fn, SemaResult& res);
    void check_function(const FuncDecl& fn, SemaResult& res);
    void check_block(const BlockStmt& blk, SemaResult& res);
    // Checks that the current function can return an error that `try` propagates from here.
    bool check_error_propagation(SourceSpan span, const SemaResult& res);
    void check_stmt(const Stmt& stmt, SemaResult& res);
    void check_switch_stmt(const SwitchStmt& sw, const Stmt& stmt, SemaResult& res);
    void check_type_switch_case(const SwitchCase& sc, SemaResult& res);
    // Checks that each expression of a case in a switch on an enum names one of its variants.
    void check_enum_case(const SwitchCase& sc, const Type* tag_ty, SemaResult& res);
    void expand_switch_clauses(const std::vector<SwitchClauseVariant>& clauses,
                               const Type* tag_ty, bool& seen_default,
                               SemaResult::ResolvedSwitchCases& out, SemaResult& res);
    Type* register_enum_decl(const EnumDecl& en, size_t pkg_id, PackageSema& p_sema, SemaResult& res);
    // Resolves the backing type and variant values; the package's constants must be declared.
    void resolve_enum_decl(const EnumDecl& en, Type* ty, SemaResult& res);
    void resolve_payload_enum_decl(const EnumDecl& en, Type* ty, SemaResult& res);
    ConstVal enum_variant_const(const Type* enum_ty, size_t index) const;
    std::optional<size_t> enum_variant_index(const ConstVal& value) const;
    // The enum type that `Name`, `pkg.Name`, `Name<T...>`, or `pkg.Name<T...>` names, or null.
    const Type* lookup_enum_type_expr(const Expr* e, SemaResult& res);
    // Returns nullopt if gi does not name a generic enum (or alias to one), or the resolved type (null on error).
    std::optional<const Type*> try_resolve_enum_generic_inst(const GenericInstExpr& gi, SemaResult& res);
    // Checks `Enum.variant`, `pkg.Enum.variant` or `.variant` (typed by hint). Returns
    // nullopt when e is not a variant expression, or its type, null after an error.
    // In a pattern, a payload variant may be named without its payload.
    std::optional<const Type*> try_check_enum_variant(const Expr* e, const Type* hint, SemaResult& res,
                                                      bool report_error = true, bool pattern = false);
    // `Enum(x)`: x must be a constant equal to one of the variants.
    const Type* check_enum_conversion(const CallExpr& call, const Expr* call_expr, const Type* enum_ty,
                                      SemaResult& res);
    // Sets the slots of the enums with payloads, once the types of their payloads are complete.
    void finalize_payload_enums(SemaResult& res);
    // `Enum.name(x)`, `pkg.Enum.name(x)` or `.name(x)` (typed by hint), or nullopt
    // when call is not one; the result is null after an error.
    std::optional<const Type*> try_check_enum_construct(const CallExpr& call, const Expr* call_expr,
                                                        const Type* hint, SemaResult& res);
    void check_enum_switch(const SwitchStmt& sw, const Stmt& stmt, const Type* tag_ty, bool seen_default,
                           SemaResult& res);
    void check_multi_assign(const MultiAssignStmt& ma, const Stmt& stmt, SemaResult& res);
    void check_delayed_call(const Expr& expr, std::string_view keyword, SemaResult& res);
    // Rejects operations that a runtime-mode function may not perform.
    void check_runtime_mode(const FuncDecl& fn, const SemaResult& res);
    void check_globals(const File& file, PackageSema& p_sema, SemaResult& res);
    template <typename DeclT>
    const Type* check_global(const DeclT& decl, PackageSema& p_sema, SemaResult& res);
    void check_global_initializer(const std::string& name, const Expr* init, const Type* ty, SemaResult& res);
    void coerce_tuple_element_to_any(const Expr* tuple, size_t index, SemaResult& res);
    void check_comptime_if(const ComptimeIfStmt& cif, const Stmt& stmt, SemaResult& res);
    void check_comptime_for(const ComptimeForStmt& cfor, const Stmt& stmt, SemaResult& res);
    // Calls body once for each item of range, with var bound to the item.
    void for_each_comptime_item(const ComptimeRange& range, const std::string& var, SemaResult& res,
                                const std::function<void()>& body);

    bool is_valid_attr_field_type(const Type* ty) const noexcept;
    ConstVal make_zero_const_val(const Type* ty) const;
    std::optional<ConstVal> eval_const_expr(const Expr* e, const Type* expected_ty, SemaResult& res,
                                            bool report_error = true);
    // Like eval_const_expr, but also converts to an interface and from nil in an attribute.
    std::optional<ConstVal> eval_const_as(const Expr* e, const Type* to, SemaResult& res, bool report_error);
    // annotated is the type of the target: that of a field, or the declared type. Null for a function.
    void check_attrs(const std::vector<AttrSpec>& specs, std::vector<AttrInstance>& out, SemaResult& res,
                     AttrTarget target, const Type* annotated);
    // Checks the attribute functions of a file, which must happen before attributes call them.
    void check_attr_funcs(const File& file, SemaResult& res);
    void check_attr_func(const FuncDecl& fn, SemaResult& res);
    // Runs check to check a function on its own, while another may be half checked.
    void check_apart(size_t pkg_id, std::string_view file, const std::unordered_map<std::string, size_t>* file_imports,
                     std::unordered_map<std::string, const Type*> bindings, SemaResult& res,
                     const std::function<void()>& check);
    // Makes sure that the body of fn is checked, so that an attribute can run it now. Returns what
    // stops that, if anything: an empty string after an error that was reported.
    std::optional<std::string> prepare_for_comptime(const FuncDecl& fn, SemaResult& res);
    // Reports an error and returns false in a function that is checked before the attributes of type are known.
    bool can_read_attrs(const Type* type, SourceSpan span, std::string_view name);
    // Checks `@func(...)`, and returns the type of the attribute it makes, or null after an error.
    const Type* check_attr_call(const Expr& expr, const Type* annotated, SemaResult& res);
    std::optional<ConstVal> eval_attr_call(const Expr& expr, const Type* annotated, SemaResult& res);
    size_t error_count() const noexcept;
    // Makes a function of a lambda written in an attribute. Its body is ordinary code that runs at
    // run time, so it is checked with the other functions, once every attribute is known.
    const Type* declare_attr_lambda(const FuncLitExpr& lit, const Expr* expr, std::vector<const Type*> params,
                                    const Type* return_type, SemaResult& res);
    // Evaluates the attributes of a struct and its fields.
    void check_struct_attrs(const StructDecl& decl, const Type* type, SemaResult& res);
    // Evaluates the attributes of the package-level declarations of a file.
    void check_declared_attrs(const File& file, SemaResult& res);
    // Evaluates the attributes of a generic instance, or records it until they can be.
    void add_instance_attrs(PendingInstanceAttrs instance, SemaResult& res);
    void check_instance_attrs(PendingInstanceAttrs instance, SemaResult& res);
    void check_pending_instance_attrs(SemaResult& res);
    // The attributes that a field gets from the alias te names, if any, and the aliases that one names.
    std::vector<AttrInstance> alias_attrs(const TypeExpr* te, SemaResult& res);
    // The attributes declared on a type; none for types that cannot have any.
    const std::vector<AttrInstance>& type_attrs(const Type* type, SemaResult& res);
    void check_func_hints(const FuncDecl& fn, SemaResult& res);
    void check_source_caller(const CallExpr& call, const SemaResult& res);
    std::optional<ComptimeFieldBinding> lookup_comptime_field(std::string_view name) const;
    std::optional<const Type*> try_check_comptime_field(const FieldExpr& field, const Expr* field_expr,
                                                        SemaResult& res);
    std::optional<const Type*> try_check_comptime_call(const CallExpr& call, const Expr* call_expr,
                                                       SemaResult& res);

    // The attribute whose value is being checked, and how many function frames were around it.
    const AttrSpec* attr_spec_ = nullptr;
    size_t attr_frame_depth_ = 0;

    const Type* check_expr(const Expr* expr, SemaResult& res, const Type* hint = nullptr);
    const Type* check_func_lit(const FuncLitExpr& lit, const Expr* expr, SemaResult& res,
                               const ClosureHint* hint = nullptr);
    const Type* check_generic_inst_expr(const GenericInstExpr& gi, const Expr* gi_expr,
                                        SemaResult& res, bool for_call,
                                        const FuncDecl** out_fn = nullptr,
                                        bool* out_is_method = nullptr,
                                        bool* out_auto_addr = nullptr,
                                        bool* out_auto_deref = nullptr);
    const Type* check_call(const CallExpr& call, const Expr* call_expr, SemaResult& res);
    const Type* check_call_target(const CallExpr& call, const Expr* call_expr, SemaResult& res);
    void check_atomic_call(const CallExpr& call, const Expr* call_expr, SemaResult& res);
    // A variadic callee takes its last parameter as a slice `[]T`. Its trailing
    // arguments are packed into one slice literal, unless the call spreads a slice.
    bool check_call_args(const std::vector<const Type*>& param_types, bool variadic, const CallExpr& call,
                         const Expr* call_expr, std::string_view target_name, SemaResult& res,
                         const std::vector<bool>* already_checked = nullptr);
    bool check_variadic_call_args(const std::vector<const Type*>& param_types, const CallExpr& call,
                                  const Expr* call_expr, std::string_view target_name, SemaResult& res,
                                  const std::vector<bool>* already_checked);
    // Whether a call passes as many arguments as generic function `tmpl` takes, reporting it if not.
    bool check_generic_arg_count(const FuncDecl& tmpl, const CallExpr& call, const Expr* call_expr,
                                 std::string_view target_name);
    const Type* check_fmt_call(const CallExpr& call, const Expr* call_expr, ResolvedCall::Kind kind,
                               SemaResult& res);
    const Type* check_field(const FieldExpr& field, const Expr* field_expr, SemaResult& res);
    // `hint` types a literal written without a type name, `{...}`.
    const Type* check_struct_lit(const StructLitExpr& lit, SourceSpan span, SemaResult& res,
                                 const Type* hint = nullptr);
    // Gives a `{...}` written without its type the node its expected type calls for.
    void shape_untyped_lit(const Expr* expr, const Type* hint);
    const Type* check_slice_lit(const SliceLitExpr& lit, SourceSpan span, SemaResult& res,
                                const Type* hint = nullptr);
    const Type* check_array_lit(const ArrayLitExpr& lit, SourceSpan span, SemaResult& res);
    std::optional<int64_t> const_index_value(const Expr* e, SemaResult& res);
    const Type* check_slice_conv(const SliceConvExpr& conv, SourceSpan span, SemaResult& res);
    const Type* check_map_lit(const MapLitExpr& lit, SourceSpan span, SemaResult& res);
    const Type* check_make(const MakeExpr& mk, SourceSpan span, SemaResult& res);
    const Type* check_index(const IndexExpr& idx, SourceSpan span, SemaResult& res);
    const Type* check_slice_expr(const SliceExpr& sl, SourceSpan span, SemaResult& res);

    bool satisfies_interface(const Type* concrete, const Type* iface, const SemaResult& res,
                             std::string* reason = nullptr) const;
    // Reports whether a value of interface or any type source can hold a
    // dynamic type that target matches, as unbox<target> and `switch type` test.
    bool dynamic_type_possible(const Type* target, const Type* source, const SemaResult& res,
                               std::string* reason) const;
    // Reports whether the function being checked is an instance of generic code.
    bool in_generic_instance() const noexcept;
    bool is_assignable(const Type* target, const Expr* rhs, SemaResult& res);
    bool is_lvalue(const Expr* expr, const SemaResult& res) const noexcept;
    // Whether field is in an attribute bound by `comptime for`. An attribute only holds
    // values in place, so its fields have no storage either.
    bool is_comptime_item_field(const FieldExpr& field, const SemaResult& res) const noexcept;
    bool is_addressable(const Expr* expr, const SemaResult& res) const noexcept;
    bool definitely_returns(const Stmt* stmt, const SemaResult& res) const noexcept;
    bool definitely_diverges(const Stmt* stmt, const SemaResult& res) const noexcept;
    bool block_definitely_diverges(const BlockStmt& blk, const SemaResult& res) const noexcept;
    bool contains_unscoped_break(const Stmt* stmt, const SemaResult& res) const noexcept;
    bool expr_contains_unscoped_break(const Expr* expr, const SemaResult& res) const noexcept;
    void note_address_taken(const Expr* expr, SemaResult& res);

    void push_scope();
    void pop_scope();
    bool declare_local(const std::string& name, const Type* ty, bool is_const,
                       const void* decl_node, SourceSpan span, SemaResult& res, SourceSpan name_span,
                       bool track_unused = true,
                       TypeSwitchState* ts_owner = nullptr);
    void record_editor_hover(SemaResult& res, SourceSpan span, const Type* type, std::string_view name = {});
    void mark_var_used(const std::string& name, size_t scope_idx);
    std::optional<VarEntry> lookup_var(const std::string& name) const;
    std::optional<std::pair<VarEntry, size_t>> lookup_var_with_scope(const std::string& name) const;
    void record_closure_capture(const std::string& name, const VarEntry& entry,
                                size_t scope_idx, SemaResult& res);
    // The compile-time value of the declaration name refers to, or null if it has none.
    const ConstVal* lookup_const(const std::string& name, bool mark_used = true);
    std::optional<size_t> lookup_import(const std::string& alias) const;

    [[nodiscard]] std::string_view declaration_file(const void* decl) const;

    DiagnosticEngine& diag_;
    std::string_view editor_file_;
    std::unordered_map<const void*, std::string_view> declaration_files_;
    std::vector<Scope> scopes_;
    std::vector<Scope> pkg_global_scopes_;
    std::vector<FuncScopeFrame> func_frames_;
    const FuncDecl* current_func_ = nullptr; // the named function being checked
    std::vector<std::unordered_map<std::string, const Type*>> type_param_scopes_;
    std::vector<std::unordered_map<std::string, ComptimeFieldBinding>> comptime_field_scopes_;
    std::vector<std::unordered_map<std::string, ConstVal>> const_value_scopes_; // parallel to scopes_
    std::unordered_map<const StructDecl*, StructInfo*> struct_decl_infos_;
    std::map<std::tuple<size_t, std::string, std::vector<const Type*>>, const Type*> mono_struct_cache_;
    std::map<std::tuple<size_t, std::string, std::vector<const Type*>>, const Type*> mono_iface_cache_;
    std::map<std::tuple<size_t, std::string, std::vector<const Type*>>, Type*> mono_enum_cache_;
    std::unordered_map<const TypeAliasDecl*, const Type*> resolved_type_aliases_;
    std::unordered_set<const TypeAliasDecl*> resolving_type_aliases_;
    std::map<std::tuple<size_t, std::string, std::vector<const Type*>>, const Type*> mono_alias_cache_;
    std::set<std::tuple<size_t, std::string, std::vector<const Type*>>> resolving_mono_aliases_;
    std::map<std::pair<const TypeAliasDecl*, std::vector<const Type*>>, std::vector<AttrInstance>> alias_attrs_;
    int alias_depth_ = 0;
    // Attributes can name constants and attribute types that are not checked while a
    // package's declarations are, so those of generic instances wait until they are.
    std::vector<PendingInstanceAttrs> pending_instance_attrs_;
    bool defer_instance_attrs_ = false;
    // The attribute functions checked so far, and whether each can be called.
    std::unordered_map<const FuncDecl*, bool> attr_funcs_;
    // The package whose attributes are being collected, which calls functions.
    std::optional<size_t> attrs_incomplete_pkg_;
    const FuncDecl* attrs_error_func_ = nullptr; // the last one that can_read_attrs reported
    enum class FuncState { Checking, Failed, Checked };
    std::unordered_map<const FuncDecl*, FuncState> func_states_; // of the functions whose bodies were reached
    std::map<std::pair<const FuncDecl*, std::vector<const Type*>>, const FuncDecl*> mono_func_cache_;
    std::map<std::pair<const Type*, std::string>, GenericMethodTemplate> generic_methods_;
    std::vector<MonoWorkItem> mono_worklist_;
    // Calls whose `...xs` argument was matched against a parameter, rightly or not.
    std::unordered_set<const CallExpr*> spread_checked_;
    std::vector<UntracedCheck> untraced_checks_;
    std::vector<BitCastCheck> bit_cast_checks_;
    // Locals of the function being checked that are too large for its stack, or
    // hold too many references to mirror into its root slots.
    std::vector<const void*> large_locals_;
    std::optional<SourceSite> unsafe_use_site_; // caller of the 'unsafe' function being instantiated
    uint64_t mono_counter_ = 0;
    const Expr* suppress_use_ident_ = nullptr;
    TypeSwitchState* type_switch_ = nullptr;
    // Bindings of `switch type` cases to check next, with the type each binds.
    std::unordered_map<const Stmt*, const Type*> pending_type_switch_bindings_;
    size_t current_pkg_id_ = 0;
    const std::unordered_map<std::string, size_t>* current_file_imports_ = nullptr;
    // Enums with payloads whose slots are not set yet, with their declarations.
    std::vector<std::pair<Type*, const EnumDecl*>> unfinished_payload_enums_;
    bool defer_mono_enum_finalize_ = false;
    int enum_inst_depth_ = 0;
    // The `v := <tag>` statements that bind a payload in an enum switch, with the enum and variant.
    std::unordered_map<const Stmt*, std::pair<const Type*, size_t>> pending_enum_bindings_;
};

} // namespace baf_lang
