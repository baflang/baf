#include "sema/typechecker_internal.hpp"

#include <format>
#include <type_traits>
#include <variant>

namespace baf_lang {

namespace {

using sema_detail::contains_traced_refs;

// Rejects everything in a runtime-mode function that could allocate, need a
// write barrier, or run code that is not runtime-mode. Codegen relies on this:
// it gives these functions no GC frame and no safepoint polls.
class RuntimeModeChecker {
public:
    RuntimeModeChecker(DiagnosticEngine& diag, const FuncDecl& fn, const PackageSema& pkg, const SemaResult& res)
        : diag_(diag), fn_(fn), pkg_(pkg), res_(res) {}

    void check() {
        if (fn_.receiver) {
            check_escape(&*fn_.receiver, fn_.receiver->name, fn_.receiver->span);
        }
        const auto sig = res_.func_sigs.find(&fn_);
        for (size_t i = 0; i < fn_.params.size(); ++i) {
            const Param& param = fn_.params[i];
            check_escape(&param, param.name, param.span);
            if (sig != res_.func_sigs.end() && i < sig->second.params.size()) {
                check_local_size(sig->second.params[i], param.name, param.span);
            }
        }
        visit(*fn_.body);
    }

private:
    void reject(SourceSpan span, std::string_view reason) {
        diag_.report_error(span, std::format("runtime-mode function '{}' {}", fn_.name, reason));
    }

    void check_escape(const void* decl, std::string_view name, SourceSpan span) {
        if (res_.escaped_vars.contains(decl)) { // A captured variable. Taking an address leaves it on the stack.
            reject(span, std::format("cannot let variable '{}' escape, which allocates", name));
        }
    }

    const Type* type_of(const Expr& expr) const {
        const auto it = res_.expr_types.find(&expr);
        return it != res_.expr_types.end() ? it->second : nullptr;
    }

    bool is_map(const Expr& expr) const {
        const Type* type = type_of(expr);
        return type != nullptr && type->is_map();
    }

    void check_global(const GlobalSymbol& global, SourceSpan span) {
        if (!global.is_const && global.type != nullptr && contains_traced_refs(global.type)) {
            reject(span, std::format("cannot use global '{}', which holds garbage-collected references", global.name));
        }
    }

    // Locals stay on the stack here even when their address is taken.
    void check_returned_address(const Expr& value) {
        const auto* unary = std::get_if<UnaryExpr>(&value.node);
        if (unary == nullptr || unary->op != TokenKind::Amp || is_heap_location(*unary->operand)) return;
        const Expr* expr = unary->operand.get();
        while (!std::holds_alternative<IdentExpr>(expr->node)) {
            if (const auto* field = std::get_if<FieldExpr>(&expr->node)) {
                if (res_.qualified_globals.contains(field)) return;
                expr = field->base.get();
            } else if (const auto* index = std::get_if<IndexExpr>(&expr->node)) {
                expr = index->base.get();
            } else {
                return;
            }
        }
        const auto decl = res_.expr_var_decls.find(expr);
        if (decl != res_.expr_var_decls.end() && decl->second != nullptr) {
            reject(value.span, std::format("cannot let variable '{}' escape, whose stack frame ends here",
                                           std::get<IdentExpr>(expr->node).name));
        }
    }

    // Naming the code to call with unsafe.func_from asserts that it suits runtime mode.
    bool is_func_from(const Expr& callee) const {
        const auto* call = std::get_if<CallExpr>(&callee.node);
        const auto it = call != nullptr ? res_.calls.find(call) : res_.calls.end();
        return it != res_.calls.end() && it->second.kind == ResolvedCall::Kind::IntrinsicFuncFrom;
    }

    // A store to a local needs no write barrier. Globals are checked where they are named.
    bool is_heap_location(const Expr& target) const {
        const Expr* expr = &target;
        while (true) {
            if (const auto* field = std::get_if<FieldExpr>(&expr->node)) {
                if (res_.qualified_globals.contains(field)) return false;
                const auto it = res_.fields.find(field);
                if (it != res_.fields.end() && it->second.auto_deref) return true;
                expr = field->base.get();
            } else if (const auto* index = std::get_if<IndexExpr>(&expr->node);
                       index != nullptr && type_of(*index->base) != nullptr && type_of(*index->base)->is_array()) {
                expr = index->base.get();
            } else {
                break;
            }
        }
        return !std::holds_alternative<IdentExpr>(expr->node);
    }

    // Codegen puts a local this large on the heap.
    void check_local_size(const Type* type, std::string_view name, SourceSpan span) {
        if (type == nullptr) return;
        const uint64_t size = sema_detail::layout_of(type).size;
        if (size > kMaxStackValueBytes) {
            reject(span, std::format("cannot declare '{}' of {} bytes, which is allocated on the heap", name, size));
        }
    }

    void check_store(const Expr& target) {
        const Type* type = type_of(target);
        if (type != nullptr && contains_traced_refs(type) && is_heap_location(target)) {
            reject(target.span, "cannot store a garbage-collected reference in the heap, which needs a write barrier");
        }
    }

    void visit(const std::unique_ptr<Expr>& expr) {
        if (expr) visit(*expr);
    }

    void visit(const std::unique_ptr<Stmt>& stmt) {
        if (stmt) visit(*stmt);
    }

    void visit(const BlockStmt& block) {
        for (const auto& stmt : block.stmts) visit(*stmt);
    }

    void visit_call(const Expr& expr, const CallExpr& call) {
        using Kind = ResolvedCall::Kind;
        const auto it = res_.calls.find(&call);
        if (it == res_.calls.end()) return; // already diagnosed
        const ResolvedCall& resolved = it->second;
        for (const auto& arg : call.args) visit(*arg);

        switch (resolved.kind) {
        case Kind::DirectFunc:
        case Kind::Method:
            if (const auto* field = std::get_if<FieldExpr>(&call.callee->node);
                field != nullptr && resolved.kind == Kind::Method) {
                visit(*field->base);
            }
            if (resolved.func != nullptr && !resolved.func->is_runtime) {
                reject(expr.span, std::format("cannot call '{}', which is not runtime-mode", resolved.func->name));
            }
            break;
        case Kind::InterfaceCall:
            reject(expr.span, "cannot call an interface method, which may not be runtime-mode");
            break;
        case Kind::ClosureCall:
            if (is_func_from(*call.callee)) {
                visit(*call.callee);
                break;
            }
            reject(expr.span, "cannot call a function value, which may not be runtime-mode");
            break;
        case Kind::BuiltinAppend:
            reject(expr.span, "cannot use 'append', which allocates");
            break;
        case Kind::BuiltinGrow:
            reject(expr.span, "cannot use 'grow', which allocates");
            break;
        case Kind::BuiltinDelete:
        case Kind::BuiltinShrink:
            reject(expr.span, "cannot use maps");
            break;
        case Kind::BuiltinLen:
            if (is_map(*call.args[0])) reject(expr.span, "cannot use maps");
            break;
        case Kind::BuiltinCopy:
            if (const Type* dst = type_of(*call.args[0]); dst != nullptr && dst->is_slice() &&
                                                          contains_traced_refs(dst->elem)) {
                reject(expr.span, "cannot copy garbage-collected references, which needs a write barrier");
            }
            break;
        case Kind::BuiltinPanic:
            if (const Type* arg = type_of(*call.args[0]);
                res_.iface_coercions.contains(call.args[0].get()) || (arg != nullptr && arg->is_interface())) {
                reject(expr.span, "cannot panic with an error value, whose 'error' method may not be runtime-mode");
            }
            break;
        case Kind::BuiltinFmtPrintf:
        case Kind::BuiltinFmtSprintf:
        case Kind::IntrinsicTaskStart:
            reject(expr.span, std::format("cannot call '{}', which is not runtime-mode", resolved.func->name));
            break;
        case Kind::Conversion:
            if (resolved.conversion_target != nullptr && resolved.conversion_target->is_string()) {
                reject(expr.span, "cannot convert a value to 'str', which allocates");
            }
            break;
        default:
            break; // The other builtins and intrinsics compile to a few instructions or a raw system call.
        }
    }

    void visit(const Expr& expr) {
        if (const auto it = res_.iface_coercions.find(&expr); it != res_.iface_coercions.end()) {
            // Pointers are stored in an interface directly.
            if (const Type* type = type_of(expr); type != nullptr && !type->is_pointer() && !type->is_nil()) {
                reject(expr.span, std::format("cannot convert '{}' to '{}', which allocates",
                                              type->name, it->second->name));
            }
        }
        if (res_.any_tuple_coercions.contains(&expr)) {
            reject(expr.span, "cannot convert a value to 'any', which allocates");
        }
        if (res_.comptime_expr_values.contains(&expr)) return;
        if (res_.comptime_field_access.contains(&expr)) {
            visit(*std::get<CallExpr>(expr.node).args[0]);
            return;
        }
        std::visit([&](const auto& node) {
            using T = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<T, IdentExpr>) {
                const auto decl = res_.expr_var_decls.find(&expr);
                if (decl == res_.expr_var_decls.end() || decl->second != nullptr) return;
                if (const auto global = pkg_.globals.find(node.name); global != pkg_.globals.end()) {
                    check_global(global->second, expr.span);
                }
            } else if constexpr (std::is_same_v<T, UnaryExpr>) {
                if (node.op == TokenKind::Amp && std::holds_alternative<StructLitExpr>(node.operand->node)) {
                    reject(expr.span, "cannot take the address of a struct literal, which allocates");
                }
                visit(*node.operand);
            } else if constexpr (std::is_same_v<T, BinaryExpr>) {
                visit(*node.lhs);
                visit(*node.rhs);
                if (const Type* type = type_of(expr);
                    node.op == TokenKind::Plus && type != nullptr && type->is_string()) {
                    reject(expr.span, "cannot concatenate strings, which allocates");
                }
            } else if constexpr (std::is_same_v<T, CallExpr>) {
                visit_call(expr, node);
            } else if constexpr (std::is_same_v<T, FieldExpr>) {
                if (const auto global = res_.qualified_globals.find(&node); global != res_.qualified_globals.end()) {
                    check_global(global->second, expr.span);
                    return;
                }
                if (res_.func_values.contains(&expr)) return;
                visit(*node.base);
                if (res_.bound_methods.contains(&node)) {
                    reject(expr.span, std::format("cannot use method '{}' as a value, which allocates", node.field));
                }
            } else if constexpr (std::is_same_v<T, StructLitExpr>) {
                for (const auto& field : node.fields) visit(*field.value);
            } else if constexpr (std::is_same_v<T, ArrayLitExpr>) {
                for (const auto& elem : node.elems) visit(*elem);
            } else if constexpr (std::is_same_v<T, SliceLitExpr>) {
                reject(expr.span, "cannot use a slice literal, which allocates");
            } else if constexpr (std::is_same_v<T, SliceConvExpr>) {
                reject(expr.span, "cannot convert a value to a slice, which allocates");
            } else if constexpr (std::is_same_v<T, MapLitExpr>) {
                reject(expr.span, "cannot use maps");
            } else if constexpr (std::is_same_v<T, NewExpr>) {
                reject(expr.span, "cannot use 'new', which allocates");
            } else if constexpr (std::is_same_v<T, MakeExpr>) {
                reject(expr.span, "cannot use 'make', which allocates");
            } else if constexpr (std::is_same_v<T, IndexExpr>) {
                visit(*node.base);
                visit(*node.index);
                if (is_map(*node.base)) reject(expr.span, "cannot use maps");
            } else if constexpr (std::is_same_v<T, SliceExpr>) {
                visit(*node.base);
                visit(node.low);
                visit(node.high);
            } else if constexpr (std::is_same_v<T, FuncLitExpr>) {
                if (const auto it = res_.closure_captures.find(&node);
                    it != res_.closure_captures.end() && !it->second.empty()) {
                    reject(expr.span, "cannot capture variables in a closure, which allocates");
                }
            } else if constexpr (std::is_same_v<T, TryExpr>) {
                visit(*node.operand);
            } else if constexpr (std::is_same_v<T, CatchExpr>) {
                visit(*node.lhs);
                check_escape(&expr, node.err_binding, expr.span);
                visit(*node.handler);
            } else if constexpr (std::is_same_v<T, OrExpr>) {
                visit(*node.lhs);
                visit(node.fallback_expr);
                if (node.fallback_block) visit(*node.fallback_block);
            } else {
                // Literals, and generic functions used as values.
            }
        }, expr.node);
    }

    void visit(const Stmt& stmt) {
        std::visit([&](const auto& node) {
            using T = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<T, std::unique_ptr<BlockStmt>>) {
                visit(*node);
            } else if constexpr (std::is_same_v<T, VarStmt> || std::is_same_v<T, ConstStmt> ||
                                 std::is_same_v<T, ShortVarStmt>) {
                check_escape(&stmt, node.name, stmt.span);
                if constexpr (!std::is_same_v<T, ConstStmt>) {
                    const auto type = res_.stmt_types.find(&stmt);
                    check_local_size(type != res_.stmt_types.end() ? type->second : nullptr, node.name, stmt.span);
                }
                visit(node.init);
            } else if constexpr (std::is_same_v<T, CommaOkStmt>) {
                reject(stmt.span, "cannot use maps");
            } else if constexpr (std::is_same_v<T, MultiAssignStmt>) {
                visit_multi_assign(node);
            } else if constexpr (std::is_same_v<T, AssignStmt>) {
                visit(*node.target);
                visit(*node.value);
                if (const Type* type = type_of(*node.target);
                    node.op == TokenKind::PlusAssign && type != nullptr && type->is_string()) {
                    reject(stmt.span, "cannot concatenate strings, which allocates");
                }
                check_store(*node.target);
            } else if constexpr (std::is_same_v<T, IncDecStmt>) {
                visit(*node.target);
            } else if constexpr (std::is_same_v<T, IfStmt>) {
                visit(node.init);
                visit(*node.cond);
                visit(*node.then_block);
                visit(node.else_stmt);
            } else if constexpr (std::is_same_v<T, ForStmt>) {
                visit(node.init);
                visit(node.cond);
                visit(node.post);
                visit(*node.body);
            } else if constexpr (std::is_same_v<T, ForRangeStmt>) {
                check_escape(&stmt, node.key_name, stmt.span);
                check_escape(&node.val_name, node.val_name.value_or(""), stmt.span);
                visit(*node.iterable);
                if (is_map(*node.iterable)) reject(node.iterable->span, "cannot use maps");
                if (const Type* iter_ty = type_of(*node.iterable); iter_ty != nullptr && iter_ty->is_func()) {
                    reject(node.iterable->span, "cannot range over a function value");
                }
                visit(*node.body);
            } else if constexpr (std::is_same_v<T, SwitchStmt>) {
                visit(node.init);
                visit(node.tag);
                const auto it = res_.resolved_switch_cases.find(&stmt);
                if (it == res_.resolved_switch_cases.end()) return;
                for (const SwitchCase* clause : it->second.cases) {
                    for (const auto& value : clause->exprs) visit(*value);
                    for (const auto& sub : clause->body) visit(*sub);
                }
            } else if constexpr (std::is_same_v<T, DeferStmt>) {
                reject(stmt.span, "cannot use 'defer', which allocates");
            } else if constexpr (std::is_same_v<T, ReturnStmt>) {
                for (const auto& value : node.values) {
                    visit(*value);
                    check_returned_address(*value);
                }
            } else if constexpr (std::is_same_v<T, ComptimeIfStmt>) {
                const auto taken = res_.comptime_if_taken.find(&stmt);
                if (taken == res_.comptime_if_taken.end()) return;
                if (taken->second) {
                    visit(*node.then_block);
                } else {
                    visit(node.else_stmt);
                }
            } else if constexpr (std::is_same_v<T, ComptimeForStmt>) {
                const auto blocks = res_.comptime_unrolled_blocks.find(&stmt);
                if (blocks == res_.comptime_unrolled_blocks.end()) return;
                for (const auto& block : blocks->second) visit(*block);
            } else if constexpr (std::is_same_v<T, ExprStmt>) {
                visit(*node.expr);
            } else {
                static_assert(std::is_same_v<T, BreakStmt> || std::is_same_v<T, ContinueStmt>);
            }
        }, stmt.node);
    }

    void visit_multi_assign(const MultiAssignStmt& node) {
        for (const auto& value : node.values) visit(*value);
        const Type* tuple = node.values.size() == 1 ? type_of(*node.values[0]) : nullptr;
        for (size_t i = 0; i < node.targets.size(); ++i) {
            const Expr& target = *node.targets[i];
            const auto* ident = std::get_if<IdentExpr>(&target.node);
            if (ident != nullptr && ident->name == "_") continue;
            check_escape(&target, ident != nullptr ? ident->name : "", target.span);
            visit(target);
            check_store(target);

            const Type* type = type_of(target);
            if (tuple == nullptr || !tuple->is_tuple() || type == nullptr) continue;
            const Type* value = tuple->tuple_elems[i];
            if (type->is_interface() && value != type && !value->is_pointer()) {
                reject(target.span, std::format("cannot convert '{}' to '{}', which allocates",
                                                value->name, type->name));
            }
        }
    }

    DiagnosticEngine& diag_;
    const FuncDecl& fn_;
    const PackageSema& pkg_;
    const SemaResult& res_;
};

} // namespace

void TypeChecker::check_runtime_mode(const FuncDecl& fn, const SemaResult& res) {
    if (!fn.is_runtime || fn.is_asm) return;
    const PackageSema& pkg = res.packages[current_pkg_id_];
    if (pkg.std_package_path.empty()) {
        diag_.report_error(fn.span, "'runtime' functions are reserved for the standard library");
        return;
    }
    // The checks need complete type information, which generic functions only have once instantiated.
    if (fn.body && res.func_sigs.contains(&fn) && !diag_.has_errors()) {
        RuntimeModeChecker(diag_, fn, pkg, res).check();
    }
}

} // namespace baf_lang
