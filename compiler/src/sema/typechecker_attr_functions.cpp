#include "ast/ast_clone.hpp"
#include "sema/typechecker_internal.hpp"

#include <algorithm>
#include <format>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>

namespace baf_lang {

namespace {

using sema_detail::convert_const_numeric;
using sema_detail::fold_int_binary;
using sema_detail::make_int_const;

// Attributes the compiler acts on, some before any constant is known, so only a literal can write them.
bool is_compiler_attr(const Type* type, const SemaResult& res) {
    const StructInfo& info = *type->struct_info;
    const std::string& owner = res.packages[info.owner_pkg_id].std_package_path;
    return owner == "unsafe" || owner == "hint" || (owner == "source" && info.name == "TrackCaller");
}

bool is_attr_type(const Type* type) {
    return type != nullptr && type->is_user_struct() && type->struct_info->is_attr;
}

// The name an attribute function is called by, as in `valid.text`.
std::string callee_name(const CallExpr& call) {
    if (const auto* id = std::get_if<IdentExpr>(&call.callee->node)) return id->name;
    const auto& field = std::get<FieldExpr>(call.callee->node);
    return std::get<IdentExpr>(field.base->node).name + "." + field.field;
}

// Rejects everything that AttrEvaluator does not run, so that an attribute
// function which cannot work is reported where it is declared.
class AttrCodeChecker {
public:
    AttrCodeChecker(DiagnosticEngine& diag, std::string subject, bool in_function, const SemaResult& res)
        : diag_(diag), subject_(std::move(subject)), in_function_(in_function), res_(res) {}

    void visit(const BlockStmt& block) {
        for (const auto& stmt : block.stmts) visit(*stmt);
    }

    void visit(const Expr& expr) {
        if (res_.iface_coercions.contains(&expr) || res_.any_tuple_coercions.contains(&expr)) {
            reject(expr.span, "convert a value to an interface or 'any'");
            return;
        }
        // A function by name, or a lambda in an argument.
        if (res_.func_values.contains(&expr)) return;
        std::visit([&](const auto& node) {
            using T = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<T, IntLitExpr> || std::is_same_v<T, FloatLitExpr> ||
                          std::is_same_v<T, BoolLitExpr> || std::is_same_v<T, StringLitExpr> ||
                          std::is_same_v<T, DotIdentExpr>) {
                // Constants.
            } else if constexpr (std::is_same_v<T, NilExpr>) {
                if (const Type* type = type_of(expr); type == nullptr || !type->is_slice()) {
                    reject(expr.span, "use 'nil' except as a slice");
                }
            } else if constexpr (std::is_same_v<T, IdentExpr>) {
                const auto decl = res_.expr_var_decls.find(&expr);
                const bool is_local = decl != res_.expr_var_decls.end() && decl->second != nullptr;
                if (!is_local && !res_.comptime_expr_values.contains(&expr)) {
                    reject(expr.span, std::format("use package-level variable '{}'", node.name));
                }
            } else if constexpr (std::is_same_v<T, UnaryExpr>) {
                const bool makes_object =
                    node.op == TokenKind::Amp && std::holds_alternative<StructLitExpr>(node.operand->node);
                if (!makes_object && (node.op == TokenKind::Amp || node.op == TokenKind::Star)) {
                    reject(expr.span, "use pointers");
                    return;
                }
                visit(*node.operand);
            } else if constexpr (std::is_same_v<T, BinaryExpr>) {
                if (const Type* type = type_of(*node.lhs); type != nullptr && type->is_slice()) {
                    reject(expr.span, "compare a slice with 'nil'; use 'len'");
                    return;
                }
                visit(*node.lhs);
                visit(*node.rhs);
            } else if constexpr (std::is_same_v<T, CallExpr>) {
                visit_call(expr, node);
            } else if constexpr (std::is_same_v<T, FieldExpr>) {
                if (res_.comptime_expr_values.contains(&expr)) return;
                if (const auto global = res_.qualified_globals.find(&node); global != res_.qualified_globals.end()) {
                    if (!global->second.is_const) {
                        reject(expr.span, std::format("use package-level variable '{}'", global->second.name));
                    }
                    return;
                }
                if (res_.bound_methods.contains(&node)) {
                    reject(expr.span, "use a method as a value");
                    return;
                }
                if (const auto field = res_.fields.find(&node); field != res_.fields.end() && field->second.auto_deref) {
                    reject(expr.span, "use pointers");
                    return;
                }
                visit(*node.base);
            } else if constexpr (std::is_same_v<T, StructLitExpr>) {
                for (const auto& field : node.fields) visit(*field.value);
            } else if constexpr (std::is_same_v<T, SliceLitExpr>) {
                for (const auto& elem : node.elems) visit(*elem);
            } else if constexpr (std::is_same_v<T, IndexExpr>) {
                if (const Type* type = type_of(*node.base); type != nullptr && !type->is_slice() && !type->is_string()) {
                    reject(expr.span, std::format("index a value of type '{}'", type->name));
                    return;
                }
                visit(*node.base);
                visit(*node.index);
            } else if constexpr (std::is_same_v<T, SliceExpr>) {
                if (const Type* type = type_of(*node.base); type != nullptr && !type->is_slice() && !type->is_string()) {
                    reject(expr.span, std::format("slice a value of type '{}'", type->name));
                    return;
                }
                visit(*node.base);
                if (node.low) visit(*node.low);
                if (node.high) visit(*node.high);
            } else if constexpr (std::is_same_v<T, ArrayLitExpr>) {
                reject(expr.span, "use arrays");
            } else if constexpr (std::is_same_v<T, SliceConvExpr>) {
                reject(expr.span, "convert a value to a slice");
            } else if constexpr (std::is_same_v<T, MapLitExpr>) {
                reject(expr.span, "use maps");
            } else if constexpr (std::is_same_v<T, NewExpr>) {
                reject(expr.span, "use 'new'");
            } else if constexpr (std::is_same_v<T, MakeExpr>) {
                reject(expr.span, "use 'make'");
            } else if constexpr (std::is_same_v<T, FuncLitExpr>) {
                reject(expr.span, "use closures");
            } else if constexpr (std::is_same_v<T, GenericInstExpr>) {
                reject(expr.span, "use a function as a value");
            } else if constexpr (std::is_same_v<T, TryExpr>) {
                reject(expr.span, "use 'try'");
            } else if constexpr (std::is_same_v<T, CatchExpr>) {
                reject(expr.span, "use 'catch'");
            } else {
                static_assert(std::is_same_v<T, OrExpr>);
                reject(expr.span, "use 'or'");
            }
        }, expr.node);
    }

private:
    void reject(SourceSpan span, std::string_view action) {
        diag_.report_error(span, std::format("{} runs at compile time and cannot {}", subject_, action));
    }

    const Type* type_of(const Expr& expr) const {
        const auto it = res_.expr_types.find(&expr);
        return it != res_.expr_types.end() ? it->second : nullptr;
    }

    void visit_call(const Expr& expr, const CallExpr& call) {
        if (const auto* inst = std::get_if<GenericInstExpr>(&call.callee->node); inst != nullptr && in_function_) {
            // Attribute functions run while attributes are still being collected.
            if (const auto* id = std::get_if<IdentExpr>(&inst->target->node);
                id != nullptr && (id->name == "has_attr" || id->name == "type_attr")) {
                reject(expr.span, std::format("use '{}'", id->name));
                return;
            }
        }
        if (res_.comptime_expr_values.contains(&expr)) return;
        for (const auto& arg : call.args) visit(*arg);
        const auto it = res_.calls.find(&call);
        if (it == res_.calls.end()) {
            return; // in the operand that a constant condition skips, which is not checked
        }
        using Kind = ResolvedCall::Kind;
        const ResolvedCall& resolved = it->second;
        switch (resolved.kind) {
        case Kind::DirectFunc:
            if (!resolved.func->is_attr) {
                reject(expr.span, std::format("call '{}', which is not an 'attr' function", resolved.func->name));
            }
            break;
        case Kind::EnumConstruct:
        case Kind::IntrinsicSizeOf:
        case Kind::IntrinsicAlignOf:
            break;
        case Kind::BuiltinEnumName:
            if (resolved.receiver_auto_deref) {
                reject(expr.span, "use pointers");
                break;
            }
            visit(*std::get<FieldExpr>(call.callee->node).base);
            break;
        case Kind::BuiltinLen:
            if (const Type* type = type_of(*call.args[0]);
                type != nullptr && !type->is_slice() && !type->is_string()) {
                reject(expr.span, std::format("use a value of type '{}'", type->name));
            }
            break;
        case Kind::BuiltinPanic:
            if (const Type* type = type_of(*call.args[0]); type != nullptr && !type->is_string()) {
                reject(expr.span, "panic with a value that is not a 'str'");
            }
            break;
        case Kind::Conversion:
            if (resolved.conversion_target == nullptr || !resolved.conversion_target->is_plain_numeric()) {
                reject(expr.span, "make this conversion");
            }
            break;
        default:
            if (const auto* id = std::get_if<IdentExpr>(&call.callee->node)) {
                reject(expr.span, std::format("call '{}'", id->name));
            } else if (const auto* field = std::get_if<FieldExpr>(&call.callee->node)) {
                reject(expr.span, std::format("call '{}'", field->field));
            } else {
                reject(expr.span, "make this call");
            }
            break;
        }
    }

    // The target of an assignment: a local, or a field in one.
    void visit_target(const Expr& target) {
        const Expr* expr = &target;
        while (const auto* field = std::get_if<FieldExpr>(&expr->node)) {
            if (res_.qualified_globals.contains(field)) break;
            expr = field->base.get();
        }
        if (std::holds_alternative<IndexExpr>(expr->node)) {
            // Slices share their elements, which the evaluator's copies do not.
            reject(target.span, "assign to an element");
            return;
        }
        if (const auto* id = std::get_if<IdentExpr>(&target.node); id != nullptr && id->name == "_") return;
        visit(target);
    }

    void check_local(const Type* type, SourceSpan span) {
        if (type != nullptr && type->is_array()) reject(span, "use arrays");
    }

    void visit(const Stmt& stmt) {
        const auto visit_opt = [&](const auto& child) {
            if (child) visit(*child);
        };
        std::visit([&](const auto& node) {
            using T = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<T, std::unique_ptr<BlockStmt>>) {
                visit(*node);
            } else if constexpr (std::is_same_v<T, VarStmt> || std::is_same_v<T, ConstStmt> ||
                                 std::is_same_v<T, ShortVarStmt>) {
                if (const auto type = res_.stmt_types.find(&stmt); type != res_.stmt_types.end()) {
                    check_local(type->second, stmt.span);
                }
                if (!res_.enum_payload_bindings.contains(&stmt)) visit_opt(node.init);
            } else if constexpr (std::is_same_v<T, AssignStmt>) {
                visit(*node.value);
                visit_target(*node.target);
            } else if constexpr (std::is_same_v<T, IncDecStmt>) {
                visit_target(*node.target);
            } else if constexpr (std::is_same_v<T, IfStmt>) {
                visit_opt(node.init);
                visit(*node.cond);
                visit(*node.then_block);
                visit_opt(node.else_stmt);
            } else if constexpr (std::is_same_v<T, ForStmt>) {
                visit_opt(node.init);
                visit_opt(node.cond);
                visit_opt(node.post);
                visit(*node.body);
            } else if constexpr (std::is_same_v<T, ForRangeStmt>) {
                const Type* type = type_of(*node.iterable);
                if (type != nullptr && !type->is_slice() && !type->is_string() && !type->is_plain_integer()) {
                    reject(node.iterable->span, std::format("range over a value of type '{}'", type->name));
                    return;
                }
                visit(*node.iterable);
                visit(*node.body);
            } else if constexpr (std::is_same_v<T, SwitchStmt>) {
                if (node.is_type_switch) {
                    reject(stmt.span, "use 'switch type'");
                    return;
                }
                visit_opt(node.init);
                visit_opt(node.tag);
                for (const auto& clause : node.clauses) {
                    const auto* sc = std::get_if<SwitchCase>(&clause);
                    if (sc == nullptr) {
                        reject(stmt.span, "use 'comptime' cases");
                        return;
                    }
                    for (const auto& value : sc->exprs) visit(*value);
                    for (const auto& sub : sc->body) visit(*sub);
                }
            } else if constexpr (std::is_same_v<T, ReturnStmt>) {
                for (const auto& value : node.values) visit(*value);
            } else if constexpr (std::is_same_v<T, ComptimeIfStmt>) {
                visit(*node.cond);
                const auto taken = res_.comptime_if_taken.find(&stmt);
                if (taken == res_.comptime_if_taken.end()) return;
                if (taken->second) {
                    visit(*node.then_block);
                } else {
                    visit_opt(node.else_stmt);
                }
            } else if constexpr (std::is_same_v<T, ExprStmt>) {
                visit(*node.expr);
            } else if constexpr (std::is_same_v<T, MultiAssignStmt>) {
                reject(stmt.span, "assign multiple values");
            } else if constexpr (std::is_same_v<T, CommaOkStmt>) {
                reject(stmt.span, "use maps");
            } else if constexpr (std::is_same_v<T, DeferStmt>) {
                reject(stmt.span, "use 'defer'");
            } else if constexpr (std::is_same_v<T, ComptimeForStmt>) {
                reject(stmt.span, "use 'comptime for'");
            } else {
                static_assert(std::is_same_v<T, BreakStmt> || std::is_same_v<T, ContinueStmt>);
            }
        }, stmt.node);
    }

    DiagnosticEngine& diag_;
    std::string subject_;
    bool in_function_;
    const SemaResult& res_;
};

// Runs a call to an attribute function on the checked syntax tree. It accepts
// what AttrCodeChecker does.
//
// Values are held as ConstVal, with two differences from the constants of a
// program, which normalize and to_constant convert between: a slice holds its
// elements in struct_fields, and an enum with payloads holds its tag and then
// the payload of its variant, if that has one.
class AttrEvaluator {
public:
    explicit AttrEvaluator(const SemaResult& res) : res_(res) {}

    std::optional<ConstVal> run(const Expr& call) {
        auto value = eval(call);
        if (!value) return std::nullopt;
        return to_constant(std::move(*value), call.span);
    }

    // Why run returned nothing. Empty if a part of the program was not understood,
    // which an error reported earlier explains.
    const std::string& error() const noexcept { return error_; }
    bool panicked() const noexcept { return panicked_; }
    // Where it happened, in the function it happened in. That is null for an argument.
    SourceSpan error_span() const noexcept { return error_span_; }
    const FuncDecl* error_func() const noexcept { return error_func_; }

private:
    static constexpr size_t kMaxSteps = 1'000'000;
    static constexpr size_t kMaxDepth = 100;
    static constexpr size_t kMaxStringBytes = 1 << 20;

    enum class Flow { Next, Break, Continue, Return, Fail };

    struct Frame {
        const FuncDecl* func = nullptr;
        std::unordered_map<const void*, ConstVal> locals; // by declaration
        ConstVal result;
    };

    using Value = std::optional<ConstVal>;

    std::nullopt_t fail(SourceSpan span, std::string message) {
        if (!failed_) {
            failed_ = true;
            error_ = std::move(message);
            error_span_ = span;
            error_func_ = frame_ != nullptr ? frame_->func : nullptr;
        }
        return std::nullopt;
    }

    bool step(SourceSpan span) {
        if (failed_) return false;
        if (++steps_ <= kMaxSteps) return true;
        fail(span, "it takes too many steps");
        return false;
    }

    // Copies a value out of a local, counting a long string as more than one step.
    ConstVal copy(const ConstVal& value) {
        steps_ += value.str_val.size() / 64;
        return value;
    }

    const Type* type_of(const Expr& expr) const {
        const auto it = res_.expr_types.find(&expr);
        return it != res_.expr_types.end() ? it->second : nullptr;
    }

    static ConstVal zero(const Type* type) {
        ConstVal value;
        value.type = type;
        if (type->is_payload_enum()) {
            return make_enum(type, 0, std::nullopt);
        }
        if (type->is_user_struct()) {
            for (const auto& field : type->struct_info->fields) value.struct_fields.push_back(zero(field.type));
        }
        return value;
    }

    static ConstVal make_enum(const Type* type, size_t variant, Value payload) {
        const EnumInfo& info = *type->enum_info;
        ConstVal value;
        value.type = type;
        value.struct_fields.push_back(make_int_const(info.backing, info.variants[variant].u64_val));
        if (info.variants[variant].payload != nullptr) {
            value.struct_fields.push_back(payload ? std::move(*payload) : zero(info.variants[variant].payload));
        }
        return value;
    }

    static size_t variant_index(const ConstVal& value) { return value.struct_fields[0].u64_val; }

    // Converts a constant of the program.
    static ConstVal normalize(ConstVal value) {
        if (value.type == nullptr) return value;
        if (value.type->is_payload_enum()) return make_enum(value.type, variant_index(value), std::nullopt);
        if (value.type->is_user_struct()) {
            for (ConstVal& field : value.struct_fields) field = normalize(std::move(field));
        }
        return value;
    }

    // Converts the result to a constant that code generation can store.
    Value to_constant(ConstVal value, SourceSpan span) {
        const Type* type = value.type;
        if (type->is_payload_enum()) {
            const EnumVariantInfo& variant = type->enum_info->variants[variant_index(value)];
            if (variant.payload != nullptr) {
                return fail(span, std::format("the attribute holds '{}.{}', and attributes cannot store the "
                                              "payload of an enum", type->name, variant.name));
            }
            for (size_t i = 1; i < type->struct_info->fields.size(); ++i) {
                value.struct_fields.push_back(zero(type->struct_info->fields[i].type));
            }
        } else if (type->is_slice() && !value.struct_fields.empty()) {
            return fail(span, "attributes cannot store the elements of a slice");
        } else if (type->is_user_struct()) {
            for (ConstVal& field : value.struct_fields) {
                auto converted = to_constant(std::move(field), span);
                if (!converted) return std::nullopt;
                field = std::move(*converted);
            }
        }
        return value;
    }

    static uint64_t int_bits(const ConstVal& value) {
        return value.type->is_signed() ? static_cast<uint64_t>(value.i64_val) : value.u64_val;
    }

    static ConstVal make_float(const Type* type, double value) {
        ConstVal out;
        out.type = type;
        out.f64_val = type->bit_width() == 32 ? static_cast<float>(value) : value;
        return out;
    }

    static ConstVal make_bool(const Type* type, bool value) {
        ConstVal out;
        out.type = type;
        out.bool_val = value;
        return out;
    }

    static bool equal(const ConstVal& a, const ConstVal& b) {
        const Type* type = a.type;
        if (type->is_bool()) return a.bool_val == b.bool_val;
        if (type->is_string()) return a.str_val == b.str_val;
        if (type->is_float()) return a.f64_val == b.f64_val;
        if (type->is_pointer()) return a.object == b.object;
        if (type->is_struct()) return std::ranges::equal(a.struct_fields, b.struct_fields, equal);
        return int_bits(a) == int_bits(b);
    }

    template <typename T>
    static bool compare(TokenKind op, const T& a, const T& b) {
        switch (op) {
        case TokenKind::Lt: return a < b;
        case TokenKind::Le: return a <= b;
        case TokenKind::Gt: return a > b;
        default: return a >= b;
        }
    }

    // The value of expr. Points into a local where it can, and otherwise at temp, which then holds it.
    const ConstVal* view(const Expr& expr, ConstVal& temp) {
        if (std::holds_alternative<IdentExpr>(expr.node) && frame_ != nullptr) {
            const auto decl = res_.expr_var_decls.find(&expr);
            if (decl != res_.expr_var_decls.end() && decl->second != nullptr) {
                if (const auto local = frame_->locals.find(decl->second); local != frame_->locals.end()) {
                    return &local->second;
                }
            }
        } else if (const auto* field = std::get_if<FieldExpr>(&expr.node);
                   field != nullptr && !res_.comptime_expr_values.contains(&expr)) {
            if (const auto resolved = res_.fields.find(field); resolved != res_.fields.end()) {
                const ConstVal* base = view(*field->base, temp);
                return base != nullptr ? &base->struct_fields[resolved->second.field_index] : nullptr;
            }
        } else if (const auto* index = std::get_if<IndexExpr>(&expr.node);
                   index != nullptr && type_of(*index->base) != nullptr && type_of(*index->base)->is_slice()) {
            const ConstVal* base = view(*index->base, temp);
            if (base == nullptr) return nullptr;
            const auto at = eval(*index->index);
            if (!at) return nullptr;
            const size_t len = base->struct_fields.size();
            const uint64_t i = int_bits(*at);
            if (i >= len) {
                fail(expr.span, std::format("index {} is out of range for length {}", show_int(*at), len));
                return nullptr;
            }
            return &base->struct_fields[i];
        }
        auto value = eval(expr);
        if (!value) return nullptr;
        temp = std::move(*value);
        return &temp;
    }

    static std::string show_int(const ConstVal& value) {
        return value.type->is_signed() ? std::to_string(value.i64_val) : std::to_string(value.u64_val);
    }

    Value eval(const Expr& expr) {
        if (!step(expr.span)) return std::nullopt;
        const bool is_ident = std::holds_alternative<IdentExpr>(expr.node);
        if (is_ident && frame_ != nullptr) {
            // Locals come first: a constant one is also in comptime_expr_values.
            const auto decl = res_.expr_var_decls.find(&expr);
            if (decl != res_.expr_var_decls.end() && decl->second != nullptr) {
                if (const auto local = frame_->locals.find(decl->second); local != frame_->locals.end()) {
                    return copy(local->second);
                }
            }
        }
        if (const auto known = res_.comptime_expr_values.find(&expr); known != res_.comptime_expr_values.end()) {
            return normalize(known->second);
        }
        const Type* type = type_of(expr);
        if (type == nullptr) return fail(expr.span, "");
        if (const auto func = res_.func_values.find(&expr); func != res_.func_values.end()) {
            ConstVal out;
            out.type = type;
            out.func = func->second;
            return out;
        }
        return std::visit([&](const auto& node) -> Value {
            using T = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<T, IntLitExpr>) {
                if (type->is_float()) return make_float(type, static_cast<double>(node.value));
                return make_int_const(type, node.value);
            } else if constexpr (std::is_same_v<T, FloatLitExpr>) {
                return make_float(type, node.value);
            } else if constexpr (std::is_same_v<T, BoolLitExpr>) {
                return make_bool(type, node.value);
            } else if constexpr (std::is_same_v<T, StringLitExpr>) {
                ConstVal out;
                out.type = type;
                out.str_val = node.value;
                return out;
            } else if constexpr (std::is_same_v<T, NilExpr>) {
                return zero(type);
            } else if constexpr (std::is_same_v<T, UnaryExpr>) {
                return eval_unary(expr, node, type);
            } else if constexpr (std::is_same_v<T, BinaryExpr>) {
                return eval_binary(expr, node, type);
            } else if constexpr (std::is_same_v<T, CallExpr>) {
                return eval_call(expr, node, type);
            } else if constexpr (std::is_same_v<T, FieldExpr>) {
                if (const auto global = res_.qualified_globals.find(&node); global != res_.qualified_globals.end()) {
                    const auto& consts = res_.packages[global->second.pkg_id].const_values;
                    const auto value = consts.find(global->second.name);
                    if (value == consts.end()) return fail(expr.span, "");
                    return normalize(value->second);
                }
                if (!res_.fields.contains(&node)) return fail(expr.span, "");
                ConstVal temp;
                const ConstVal* value = view(expr, temp);
                return value != nullptr ? Value(copy(*value)) : std::nullopt;
            } else if constexpr (std::is_same_v<T, StructLitExpr>) {
                ConstVal out = zero(type);
                for (const auto& field : node.fields) {
                    const auto index = type->struct_info->field_map.find(field.name.value_or(""));
                    if (index == type->struct_info->field_map.end()) return fail(expr.span, "");
                    auto value = eval(*field.value);
                    if (!value) return std::nullopt;
                    out.struct_fields[index->second] = std::move(*value);
                }
                return out;
            } else if constexpr (std::is_same_v<T, SliceLitExpr>) {
                ConstVal out = zero(type);
                for (const auto& elem : node.elems) {
                    auto value = eval(*elem);
                    if (!value) return std::nullopt;
                    out.struct_fields.push_back(std::move(*value));
                }
                return out;
            } else if constexpr (std::is_same_v<T, IndexExpr>) {
                ConstVal temp;
                if (type_of(*node.base)->is_slice()) {
                    const ConstVal* value = view(expr, temp);
                    return value != nullptr ? Value(copy(*value)) : std::nullopt;
                }
                const ConstVal* base = view(*node.base, temp);
                if (base == nullptr) return std::nullopt;
                const auto index = eval(*node.index);
                if (!index) return std::nullopt;
                if (int_bits(*index) >= base->str_val.size()) {
                    return fail(expr.span, std::format("index {} is out of range for length {}", show_int(*index),
                                                       base->str_val.size()));
                }
                return make_int_const(type, static_cast<uint8_t>(base->str_val[int_bits(*index)]));
            } else if constexpr (std::is_same_v<T, SliceExpr>) {
                return eval_slice(expr, node);
            } else {
                return fail(expr.span, "");
            }
        }, expr.node);
    }

    Value eval_unary(const Expr& expr, const UnaryExpr& node, const Type* type) {
        auto value = eval(*node.operand);
        if (!value || node.op == TokenKind::Plus) return value;
        if (node.op == TokenKind::Amp) {
            auto init = to_constant(std::move(*value), expr.span);
            if (!init) return std::nullopt;
            ConstVal out;
            out.type = type;
            out.object = std::make_shared<StaticObject>(StaticObject{std::move(*init)});
            return out;
        }
        if (node.op == TokenKind::Bang) {
            value->bool_val = !value->bool_val;
            return value;
        }
        if (value->type->is_float()) {
            value->f64_val = -value->f64_val;
            return value;
        }
        std::string_view error;
        auto negated = fold_int_binary(TokenKind::Minus, value->type, 0, int_bits(*value), error);
        return negated ? negated : fail(expr.span, std::string(error));
    }

    Value eval_binary(const Expr& expr, const BinaryExpr& node, const Type* type) {
        auto lhs = eval(*node.lhs);
        if (!lhs) return std::nullopt;
        if (node.op == TokenKind::AndAnd || node.op == TokenKind::OrOr) {
            return lhs->bool_val == (node.op == TokenKind::OrOr) ? lhs : eval(*node.rhs);
        }
        auto rhs = eval(*node.rhs);
        if (!rhs) return std::nullopt;
        switch (node.op) {
        case TokenKind::Eq: return make_bool(type, equal(*lhs, *rhs));
        case TokenKind::Neq: return make_bool(type, !equal(*lhs, *rhs));
        case TokenKind::Lt:
        case TokenKind::Le:
        case TokenKind::Gt:
        case TokenKind::Ge:
            if (lhs->type->is_string()) return make_bool(type, compare(node.op, lhs->str_val, rhs->str_val));
            if (lhs->type->is_float()) return make_bool(type, compare(node.op, lhs->f64_val, rhs->f64_val));
            if (lhs->type->is_signed()) return make_bool(type, compare(node.op, lhs->i64_val, rhs->i64_val));
            return make_bool(type, compare(node.op, lhs->u64_val, rhs->u64_val));
        default: return arithmetic(node.op, *lhs, *rhs, expr.span);
        }
    }

    Value arithmetic(TokenKind op, const ConstVal& lhs, const ConstVal& rhs, SourceSpan span) {
        if (lhs.type->is_string()) {
            if (lhs.str_val.size() + rhs.str_val.size() > kMaxStringBytes) {
                return fail(span, "it makes a string that is too long");
            }
            ConstVal out = lhs;
            out.str_val += rhs.str_val;
            return out;
        }
        if (lhs.type->is_float()) {
            switch (op) {
            case TokenKind::Plus: return make_float(lhs.type, lhs.f64_val + rhs.f64_val);
            case TokenKind::Minus: return make_float(lhs.type, lhs.f64_val - rhs.f64_val);
            case TokenKind::Star: return make_float(lhs.type, lhs.f64_val * rhs.f64_val);
            default: return make_float(lhs.type, lhs.f64_val / rhs.f64_val);
            }
        }
        std::string_view error;
        auto folded = fold_int_binary(op, lhs.type, int_bits(lhs), int_bits(rhs), error);
        return folded ? folded : fail(span, std::string(error));
    }

    Value eval_slice(const Expr& expr, const SliceExpr& node) {
        auto base = eval(*node.base);
        if (!base) return std::nullopt;
        const bool is_string = base->type->is_string();
        const size_t len = is_string ? base->str_val.size() : base->struct_fields.size();
        uint64_t low = 0;
        uint64_t high = len;
        for (const auto& [bound, out] : {std::pair{node.low.get(), &low}, std::pair{node.high.get(), &high}}) {
            if (bound == nullptr) continue;
            const auto value = eval(*bound);
            if (!value) return std::nullopt;
            *out = int_bits(*value);
        }
        if (low > high || high > len) {
            return fail(expr.span, std::format("slice bounds are out of range for length {}", len));
        }
        if (is_string) {
            base->str_val = base->str_val.substr(low, high - low);
        } else {
            auto& elems = base->struct_fields;
            elems.erase(elems.begin() + static_cast<ptrdiff_t>(high), elems.end());
            elems.erase(elems.begin(), elems.begin() + static_cast<ptrdiff_t>(low));
        }
        return base;
    }

    Value eval_call(const Expr& expr, const CallExpr& call, const Type* type) {
        const auto it = res_.calls.find(&call);
        if (it == res_.calls.end()) return fail(expr.span, "");
        const ResolvedCall& resolved = it->second;
        using Kind = ResolvedCall::Kind;
        switch (resolved.kind) {
        case Kind::DirectFunc: return call_function(expr, call, *resolved.func);
        case Kind::EnumConstruct: {
            auto payload = eval(*call.args[0]);
            if (!payload) return std::nullopt;
            return make_enum(resolved.conversion_target, resolved.iface_method_index, std::move(payload));
        }
        case Kind::BuiltinEnumName: {
            const auto value = eval(*std::get<FieldExpr>(call.callee->node).base);
            if (!value) return std::nullopt;
            const auto& variants = value->type->enum_info->variants;
            const auto variant = std::ranges::find_if(variants, [&](const EnumVariantInfo& v) {
                if (value->type->is_payload_enum()) return v.u64_val == variant_index(*value);
                return value->type->is_signed() ? v.i64_val == value->i64_val : v.u64_val == value->u64_val;
            });
            ConstVal out;
            out.type = type;
            if (variant != variants.end()) out.str_val = variant->name;
            return out;
        }
        case Kind::BuiltinLen: {
            ConstVal temp;
            const ConstVal* value = view(*call.args[0], temp);
            if (value == nullptr) return std::nullopt;
            return make_int_const(type, value->type->is_string() ? value->str_val.size() : value->struct_fields.size());
        }
        case Kind::BuiltinPanic: {
            auto message = eval(*call.args[0]);
            if (!message) return std::nullopt;
            panicked_ = true;
            return fail(expr.span, message->str_val);
        }
        case Kind::IntrinsicSizeOf:
        case Kind::IntrinsicAlignOf: {
            const auto layout = sema_detail::layout_of(res_.func_sigs.at(resolved.func).type_args[0]);
            return make_int_const(type, resolved.kind == Kind::IntrinsicSizeOf ? layout.size : layout.align);
        }
        case Kind::Conversion: {
            const auto value = eval(*call.args[0]);
            if (!value) return std::nullopt;
            ConstVal out;
            if (!convert_const_numeric(*value, resolved.conversion_target, out)) return fail(expr.span, "");
            return out.type->is_float() ? make_float(out.type, out.f64_val) : out;
        }
        default: return fail(expr.span, "");
        }
    }

    Value call_function(const Expr& expr, const CallExpr& call, const FuncDecl& func) {
        const FuncSig& sig = res_.func_sigs.at(&func);
        if (!func.body || call.args.size() != func.params.size()) return fail(expr.span, "");
        Frame frame;
        frame.func = &func;
        for (size_t i = 0; i < call.args.size(); ++i) {
            auto arg = eval(*call.args[i]);
            if (!arg) return std::nullopt;
            if (arg->type != sig.params[i]) return fail(call.args[i]->span, "");
            frame.locals.insert_or_assign(&func.params[i], std::move(*arg));
        }
        if (depth_ == kMaxDepth) return fail(expr.span, "its calls nest too deeply");
        ++depth_;
        Frame* const caller = std::exchange(frame_, &frame);
        const Flow flow = exec(*func.body);
        if (flow == Flow::Next) fail(func.span, "it ended without returning");
        frame_ = caller;
        --depth_;
        if (flow != Flow::Return) return std::nullopt;
        return std::move(frame.result);
    }

    // The place an assignment writes: a local, or a field in one.
    ConstVal* place(const Expr& expr) {
        if (const auto* field = std::get_if<FieldExpr>(&expr.node)) {
            const auto resolved = res_.fields.find(field);
            ConstVal* base = resolved != res_.fields.end() ? place(*field->base) : nullptr;
            return base != nullptr ? &base->struct_fields[resolved->second.field_index] : nullptr;
        }
        const auto decl = res_.expr_var_decls.find(&expr);
        const auto local = decl != res_.expr_var_decls.end() ? frame_->locals.find(decl->second) : frame_->locals.end();
        if (local == frame_->locals.end()) {
            fail(expr.span, "");
            return nullptr;
        }
        return &local->second;
    }

    Flow exec(const BlockStmt& block) { return exec(block.stmts); }

    Flow exec(const std::vector<std::unique_ptr<Stmt>>& stmts) {
        for (const auto& stmt : stmts) {
            if (const Flow flow = exec(*stmt); flow != Flow::Next) return flow;
        }
        return Flow::Next;
    }

    // Runs the body of a loop once. Returns nothing if the loop goes on.
    std::optional<Flow> exec_loop_body(const BlockStmt& body) {
        const Flow flow = exec(body);
        if (flow == Flow::Next || flow == Flow::Continue) return std::nullopt;
        return flow == Flow::Break ? Flow::Next : flow;
    }

    Flow exec(const Stmt& stmt) {
        if (!step(stmt.span)) return Flow::Fail;
        return std::visit([&](const auto& node) -> Flow {
            using T = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<T, std::unique_ptr<BlockStmt>>) {
                return exec(*node);
            } else if constexpr (std::is_same_v<T, VarStmt> || std::is_same_v<T, ConstStmt> ||
                                 std::is_same_v<T, ShortVarStmt>) {
                if (!node.init) {
                    frame_->locals.insert_or_assign(&stmt, zero(res_.stmt_types.at(&stmt)));
                    return Flow::Next;
                }
                auto value = eval(*node.init);
                if (!value) return Flow::Fail;
                frame_->locals.insert_or_assign(&stmt, std::move(*value));
                return Flow::Next;
            } else if constexpr (std::is_same_v<T, AssignStmt>) {
                auto value = eval(*node.value);
                if (!value) return Flow::Fail;
                if (const auto* id = std::get_if<IdentExpr>(&node.target->node); id != nullptr && id->name == "_") {
                    return Flow::Next;
                }
                ConstVal* target = place(*node.target);
                if (target == nullptr) return Flow::Fail;
                if (node.op != TokenKind::Assign) {
                    value = arithmetic(binary_op(node.op), *target, *value, stmt.span);
                    if (!value) return Flow::Fail;
                }
                *target = std::move(*value);
                return Flow::Next;
            } else if constexpr (std::is_same_v<T, IncDecStmt>) {
                ConstVal* target = place(*node.target);
                if (target == nullptr) return Flow::Fail;
                auto value = arithmetic(node.op == TokenKind::PlusPlus ? TokenKind::Plus : TokenKind::Minus, *target,
                                        make_int_const(target->type, 1), stmt.span);
                if (!value) return Flow::Fail;
                *target = std::move(*value);
                return Flow::Next;
            } else if constexpr (std::is_same_v<T, IfStmt>) {
                if (node.init && exec(*node.init) == Flow::Fail) return Flow::Fail;
                const auto cond = eval(*node.cond);
                if (!cond) return Flow::Fail;
                if (cond->bool_val) return exec(*node.then_block);
                return node.else_stmt ? exec(*node.else_stmt) : Flow::Next;
            } else if constexpr (std::is_same_v<T, ForStmt>) {
                if (node.init && exec(*node.init) == Flow::Fail) return Flow::Fail;
                while (true) {
                    if (!step(stmt.span)) return Flow::Fail;
                    if (node.cond) {
                        const auto cond = eval(*node.cond);
                        if (!cond) return Flow::Fail;
                        if (!cond->bool_val) return Flow::Next;
                    }
                    if (const auto flow = exec_loop_body(*node.body)) return *flow;
                    if (node.post && exec(*node.post) == Flow::Fail) return Flow::Fail;
                }
            } else if constexpr (std::is_same_v<T, ForRangeStmt>) {
                return exec_range(stmt, node);
            } else if constexpr (std::is_same_v<T, SwitchStmt>) {
                return exec_switch(stmt, node);
            } else if constexpr (std::is_same_v<T, ReturnStmt>) {
                if (node.values.size() != 1) {
                    fail(stmt.span, "");
                    return Flow::Fail;
                }
                auto value = eval(*node.values[0]);
                if (!value) return Flow::Fail;
                frame_->result = std::move(*value);
                return Flow::Return;
            } else if constexpr (std::is_same_v<T, BreakStmt>) {
                return Flow::Break;
            } else if constexpr (std::is_same_v<T, ContinueStmt>) {
                return Flow::Continue;
            } else if constexpr (std::is_same_v<T, ComptimeIfStmt>) {
                if (res_.comptime_if_taken.at(&stmt)) return exec(*node.then_block);
                return node.else_stmt ? exec(*node.else_stmt) : Flow::Next;
            } else if constexpr (std::is_same_v<T, ExprStmt>) {
                return eval(*node.expr) ? Flow::Next : Flow::Fail;
            } else {
                fail(stmt.span, "");
                return Flow::Fail;
            }
        }, stmt.node);
    }

    Flow exec_range(const Stmt& stmt, const ForRangeStmt& node) {
        const auto iterable = eval(*node.iterable);
        if (!iterable) return Flow::Fail;
        const Type* type = iterable->type;
        uint64_t count = 0;
        if (type->is_slice()) {
            count = iterable->struct_fields.size();
        } else if (type->is_string()) {
            count = iterable->str_val.size();
        } else if (!type->is_signed() || iterable->i64_val > 0) {
            count = int_bits(*iterable);
        }
        const Type* key_type = type->is_plain_integer() ? type : res_.types.i64_t();
        for (uint64_t i = 0; i < count; ++i) {
            if (!step(stmt.span)) return Flow::Fail;
            if (node.has_key) frame_->locals.insert_or_assign(&stmt, make_int_const(key_type, i));
            if (node.val_name) {
                frame_->locals.insert_or_assign(
                    &node.val_name, type->is_slice() ? iterable->struct_fields[i]
                                                     : make_int_const(res_.types.u8_t(),
                                                                      static_cast<uint8_t>(iterable->str_val[i])));
            }
            if (const auto flow = exec_loop_body(*node.body)) return *flow;
        }
        return Flow::Next;
    }

    Flow exec_switch(const Stmt& stmt, const SwitchStmt& node) {
        if (node.init && exec(*node.init) == Flow::Fail) return Flow::Fail;
        Value tag;
        if (node.tag) {
            tag = eval(*node.tag);
            if (!tag) return Flow::Fail;
        }
        const SwitchCase* chosen = nullptr;
        for (const SwitchCase* sc : res_.resolved_switch_cases.at(&stmt).cases) {
            if (sc->is_default) {
                if (chosen == nullptr) chosen = sc;
                continue;
            }
            bool matches = false;
            for (const auto& expr : sc->exprs) {
                const auto value = eval(*expr);
                if (!value) return Flow::Fail;
                if (!tag) {
                    matches = value->bool_val;
                } else if (tag->type->is_payload_enum()) {
                    matches = variant_index(*tag) == variant_index(*value);
                } else {
                    matches = equal(*tag, *value);
                }
                if (matches) break;
            }
            if (matches) {
                chosen = sc;
                break;
            }
        }
        if (chosen == nullptr) return Flow::Next;

        Flow flow = Flow::Next;
        for (const auto& sub : chosen->body) {
            if (res_.enum_payload_bindings.contains(sub.get())) {
                frame_->locals.insert_or_assign(sub.get(), tag->struct_fields[1]);
                continue;
            }
            flow = exec(*sub);
            if (flow != Flow::Next) break;
        }
        return flow == Flow::Break ? Flow::Next : flow;
    }

    static TokenKind binary_op(TokenKind assign) {
        switch (assign) {
        case TokenKind::PlusAssign: return TokenKind::Plus;
        case TokenKind::MinusAssign: return TokenKind::Minus;
        case TokenKind::StarAssign: return TokenKind::Star;
        case TokenKind::SlashAssign: return TokenKind::Slash;
        case TokenKind::PercentAssign: return TokenKind::Percent;
        case TokenKind::AmpAssign: return TokenKind::Amp;
        case TokenKind::PipeAssign: return TokenKind::Pipe;
        case TokenKind::CaretAssign: return TokenKind::Caret;
        case TokenKind::ShlAssign: return TokenKind::Shl;
        default: return TokenKind::Shr;
        }
    }

    const SemaResult& res_;
    Frame* frame_ = nullptr;
    size_t steps_ = 0;
    size_t depth_ = 0;
    bool failed_ = false;
    bool panicked_ = false;
    std::string error_;
    SourceSpan error_span_{};
    const FuncDecl* error_func_ = nullptr;
};

} // namespace

size_t TypeChecker::error_count() const noexcept {
    return static_cast<size_t>(std::ranges::count(diag_.diagnostics(), DiagnosticLevel::Error, &Diagnostic::level));
}

void TypeChecker::check_attr_funcs(const File& file, SemaResult& res) {
    for (const auto& decl : file.decls) {
        const auto* fn = std::get_if<FuncDecl>(&decl.node);
        // Generic functions have no signature until they are instantiated.
        if (fn != nullptr && fn->is_attr && res.func_sigs.contains(fn)) check_attr_func(*fn, res);
    }
}

void TypeChecker::check_attr_func(const FuncDecl& fn, SemaResult& res) {
    const size_t errors = error_count();
    // Not callable until checked, or if a type in its signature is already in error.
    attr_funcs_[&fn] = false;
    const FuncSig& sig = res.func_sigs.at(&fn);
    if (sig.return_type != nullptr && !is_attr_type(sig.return_type)) {
        diag_.report_error(fn.return_type->span,
                           std::format("'attr' function '{}' must return an 'attr' struct, not '{}'",
                                       fn.name, sig.return_type->name));
    } else if (sig.return_type != nullptr && is_compiler_attr(sig.return_type, res)) {
        diag_.report_error(fn.return_type->span,
                           std::format("'attr' function '{}' cannot return '{}', which the compiler reads and "
                                       "must be written as '@{}{{...}}'",
                                       fn.name, sig.return_type->name, sig.return_type->name));
    }
    check_function(fn, res);
    if (error_count() != errors) return;
    AttrCodeChecker(diag_, std::format("'attr' function '{}'", fn.name), true, res).visit(*fn.body);
    attr_funcs_[&fn] = error_count() == errors && sig.return_type != nullptr &&
                       !std::ranges::contains(sig.params, nullptr);
}

void TypeChecker::check_attr_func_instance(const FuncDecl& fn, const FuncDecl& tmpl, size_t pkg_id,
                                           const std::unordered_map<std::string, size_t>* file_imports,
                                           std::unordered_map<std::string, const Type*> bindings, SemaResult& res) {
    // The function that led here may be half checked, so set its state aside.
    PackageScopeGuard scope_guard(*this, pkg_id, res);
    DiagnosticEngine::FileScope file_scope(diag_, declaration_file(&tmpl));
    sema_detail::ContextGuard guard(current_pkg_id_, pkg_id, current_file_imports_, file_imports, type_param_scopes_);
    auto outer_types = std::exchange(type_param_scopes_, {std::move(bindings)});
    auto outer_frames = std::exchange(func_frames_, {});
    auto outer_large_locals = std::exchange(large_locals_, {});
    TypeSwitchState* const outer_switch = std::exchange(type_switch_, nullptr);
    const Expr* const outer_suppress = std::exchange(suppress_use_ident_, nullptr);
    const AttrSpec* const outer_spec = std::exchange(attr_spec_, nullptr);
    check_attr_func(fn, res);
    attr_spec_ = outer_spec;
    suppress_use_ident_ = outer_suppress;
    type_switch_ = outer_switch;
    large_locals_ = std::move(outer_large_locals);
    func_frames_ = std::move(outer_frames);
    type_param_scopes_ = std::move(outer_types);
}

const Type* TypeChecker::check_attr_call(const Expr& expr, const Type* annotated, SemaResult& res) {
    const auto& call = std::get<CallExpr>(expr.node);
    const std::string name = callee_name(call);
    const size_t errors = error_count();

    size_t pkg_id = current_pkg_id_;
    const auto* id = std::get_if<IdentExpr>(&call.callee->node);
    const auto* field = std::get_if<FieldExpr>(&call.callee->node);
    if (field != nullptr) {
        const std::string& alias = std::get<IdentExpr>(field->base->node).name;
        const auto dep_id = lookup_import(alias);
        if (!dep_id) {
            diag_.report_error(field->base->span, std::format("undefined package '{}'", alias));
            return nullptr;
        }
        pkg_id = *dep_id;
    }
    const std::string& func_name = id != nullptr ? id->name : field->field;
    const PackageSema& pkg = res.packages[pkg_id];
    if (pkg.named_structs.contains(func_name)) {
        diag_.report_error(expr.span, std::format("'{}' is a type; write '@{}{{...}}'", name, name));
        return nullptr;
    }

    const auto not_attr_function = [&] {
        diag_.report_error(expr.span, std::format("'{}' is not an 'attr' function (declare with 'attr fn')", name));
        return nullptr;
    };
    const FuncDecl* func = nullptr;
    const Type* type = nullptr;
    if (const auto git = pkg.generic_funcs.find(func_name); git != pkg.generic_funcs.end()) {
        const FuncDecl* tmpl = git->second;
        if (!tmpl->is_attr) return not_attr_function();
        if (!tmpl->is_public && pkg_id != current_pkg_id_) {
            diag_.report_error(expr.span, std::format("cannot call private function '{}'", name));
            return nullptr;
        }
        if (annotated == nullptr) {
            diag_.report_error(expr.span, std::format("attribute '@{}' only applies to types and fields", name));
            return nullptr;
        }
        const std::vector<const Type*> type_args{annotated};
        const auto it = pkg.decl_file_imports.find(tmpl);
        const auto* imports = it != pkg.decl_file_imports.end() ? it->second : nullptr;
        if (!check_type_param_constraints(pkg_id, tmpl, tmpl->type_params, type_args, expr.span, res)) return nullptr;
        func = instantiate_generic_func(tmpl, pkg_id, imports,
                                        {{tmpl->type_params[0].name, annotated}}, type_args, "", expr.span, res);
        const FuncSig& sig = res.func_sigs.at(func);
        sema_detail::unpack_variadic_args(call);
        check_call_args(sig.params, sig.is_variadic, call, &expr, name, res);
        type = sig.return_type;
        res.calls[&call] = ResolvedCall{ResolvedCall::Kind::DirectFunc, func, false, false, nullptr};
        res.expr_types[&expr] = type;
    } else {
        type = check_expr(&expr, res);
        if (error_count() != errors) return nullptr;
        const auto resolved = res.calls.find(&call);
        if (resolved == res.calls.end() || resolved->second.kind != ResolvedCall::Kind::DirectFunc ||
            !resolved->second.func->is_attr) {
            return not_attr_function();
        }
        func = resolved->second.func;
    }
    if (error_count() != errors) return nullptr;

    const auto state = attr_funcs_.find(func);
    if (state == attr_funcs_.end()) {
        diag_.report_error(expr.span, std::format("'@{}' is needed by a package-level initializer, which is "
                                                  "evaluated before the package's 'attr' functions", name));
        return nullptr;
    }
    if (!state->second) return nullptr; // already reported
    AttrCodeChecker args(diag_, std::format("argument of '@{}'", name), false, res);
    for (const auto& arg : call.args) args.visit(*arg);
    return error_count() == errors ? type : nullptr;
}

const Type* TypeChecker::declare_attr_lambda(const FuncLitExpr& lit, const Expr* expr,
                                             std::vector<const Type*> params, const Type* return_type,
                                             SemaResult& res) {
    if (std::ranges::contains(params, nullptr)) return nullptr;
    if (return_type == nullptr) {
        diag_.report_error(expr->span, "cannot infer the return type of a function in an attribute "
                                       "(add an explicit return type)");
        return nullptr;
    }
    std::string name = "@";
    if (const auto* call = std::get_if<CallExpr>(&attr_spec_->value->node)) {
        name += callee_name(*call);
    } else {
        const auto& attr = std::get<StructLitExpr>(attr_spec_->value->node);
        name += attr.pkg_alias.empty() ? attr.type_name : attr.pkg_alias + "." + attr.type_name;
    }

    auto fn = std::make_unique<FuncDecl>();
    fn->span = expr->span;
    fn->name = std::move(name);
    for (const Param& p : lit.params) fn->params.push_back(clone_param(p));
    if (lit.body) {
        fn->body = clone_block(lit.body.get());
    } else {
        fn->body = std::make_unique<BlockStmt>();
        fn->body->span = lit.body_expr->span;
        auto stmt = std::make_unique<Stmt>();
        stmt->span = lit.body_expr->span;
        if (return_type->is_void()) {
            stmt->node = ExprStmt{clone_expr(lit.body_expr.get())};
        } else {
            ReturnStmt ret;
            ret.values.push_back(clone_expr(lit.body_expr.get()));
            stmt->node = std::move(ret);
        }
        fn->body->stmts.push_back(std::move(stmt));
    }

    const FuncDecl* decl = fn.get();
    FuncSig sig;
    sig.pkg_id = current_pkg_id_;
    sig.decl = decl;
    sig.name = decl->name;
    sig.is_variadic = !lit.params.empty() && lit.params.back().is_variadic;
    sig.params = std::move(params);
    sig.return_type = return_type;
    const Type* type = res.types.func_of(sig.params, return_type, sig.is_variadic);
    res.mono_mangled_names.emplace(decl, std::format("baf_attr_p{}_{}", current_pkg_id_, mono_counter_++));
    res.func_sigs.emplace(decl, std::move(sig));
    res.mono_funcs.push_back(MonoFuncEntry{current_pkg_id_, std::move(fn)});
    res.func_values[expr] = decl;
    record_editor_hover(res, lit.arrow_span, type);

    std::unordered_map<std::string, const Type*> bindings;
    for (const auto& scope : type_param_scopes_) {
        for (const auto& [param, arg] : scope) bindings.insert_or_assign(param, arg);
    }
    mono_worklist_.push_back(MonoWorkItem{decl, current_pkg_id_, current_file_imports_, std::move(bindings),
                                          diag_.file()});
    return type;
}

std::optional<ConstVal> TypeChecker::eval_attr_call(const Expr& expr, const Type* annotated, SemaResult& res) {
    AttrEvaluator evaluator(res);
    auto value = evaluator.run(expr);
    if (value) return value;

    const auto& call = std::get<CallExpr>(expr.node);
    const std::string name = callee_name(call);
    if (evaluator.panicked()) {
        const FuncSig& sig = res.func_sigs.at(res.calls.at(&call).func);
        const std::string target =
            sig.type_args.empty() || annotated == nullptr ? "" : std::format(" on type '{}'", annotated->name);
        diag_.report_error(expr.span, std::format("'@{}'{}: {}", name, target, evaluator.error()));
    } else if (!evaluator.error().empty()) {
        std::string where;
        if (const FuncDecl* func = evaluator.error_func()) {
            std::string_view file = res.func_sigs.at(func).source_file;
            file.remove_prefix(file.rfind('/') + 1); // npos + 1 is 0
            where = std::format(" (in '{}' at {}:{})", func->name, file, evaluator.error_span().start.line);
        }
        diag_.report_error(expr.span, std::format("cannot evaluate '@{}': {}{}", name, evaluator.error(), where));
    } else if (!diag_.has_errors()) {
        diag_.report_error(expr.span, std::format("cannot evaluate '@{}' at compile time", name));
    }
    return std::nullopt;
}

} // namespace baf_lang
