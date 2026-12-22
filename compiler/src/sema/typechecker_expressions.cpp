#include "sema/typechecker_internal.hpp"

#include <format>
#include <type_traits>
#include <utility>

namespace baf_lang {

using sema_detail::is_nil_lit;
using sema_detail::is_nilable_type;
using sema_detail::is_untyped_float_lit;
using sema_detail::is_untyped_int_lit;

const Type* TypeChecker::check_expr(const Expr* expr, SemaResult& res, const Type* hint) {
    if (expr == nullptr) return nullptr;
    shape_untyped_lit(expr, hint);

    const Type* ty = std::visit([&](const auto& node) -> const Type* {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, IntLitExpr>) {
            if (hint && hint->is_plain_numeric()) return hint;
            return node.is_char ? res.types.u8_t() : res.types.i64_t();
        } else if constexpr (std::is_same_v<T, FloatLitExpr>) {
            if (hint && hint->is_float()) return hint;
            return res.types.f64_t();
        } else if constexpr (std::is_same_v<T, BoolLitExpr>) {
            return res.types.bool_t();
        } else if constexpr (std::is_same_v<T, StringLitExpr>) {
            return res.types.string_t();
        } else if constexpr (std::is_same_v<T, NilExpr>) {
            if (hint && is_nilable_type(hint)) return hint;
            return res.types.nil_t();
        } else if constexpr (std::is_same_v<T, IdentExpr>) {
            if (node.name == "_") {
                diag_.report_error(expr->span, "cannot use '_' as a value");
                return nullptr;
            }
            if (auto found = lookup_var_with_scope(node.name)) {
                record_closure_capture(node.name, found->first, found->second, res);
                res.expr_var_decls[expr] = found->first.decl_node;
                if (found->first.decl_node != nullptr) {
                    record_editor_hover(res, expr->span, found->first.type, node.name);
                }
                if (expr != suppress_use_ident_) {
                    mark_var_used(node.name, found->second);
                }
                if (const ConstVal* value = lookup_const(node.name, false)) {
                    res.comptime_expr_values[expr] = *value;
                }
                return found->first.type;
            }
            const PackageSema& cur = res.packages[current_pkg_id_];
            if (auto fit = cur.funcs.find(node.name); fit != cur.funcs.end()) {
                const FuncDecl* fn = fit->second;
                const FuncSig& sig = res.func_sigs.at(fn);
                if (sig.is_intrinsic) {
                    diag_.report_error(expr->span, std::format("cannot use compiler intrinsic '{}' as a value", node.name));
                    return nullptr;
                }
                res.func_values[expr] = fn;
                return res.types.func_of(sig.params, sig.return_type, sig.is_variadic);
            }
            if (cur.generic_funcs.contains(node.name)) {
                diag_.report_error(expr->span,
                                   std::format("generic function '{}' requires explicit type arguments when used as a value",
                                               node.name));
                return nullptr;
            }
            diag_.report_error(expr->span, std::format("undefined identifier '{}'", node.name));
            return nullptr;
        } else if constexpr (std::is_same_v<T, UnaryExpr>) {
            if (node.op == TokenKind::Amp) {
                if (const auto* slit = std::get_if<StructLitExpr>(&node.operand->node);
                    slit != nullptr && slit->type_name.empty()) {
                    diag_.report_error(expr->span,
                                       hint != nullptr && hint->is_pointer() && hint->elem->is_user_struct()
                                           ? std::format("cannot infer type of struct literal behind '&'; write `&{}{{...}}`",
                                                         hint->elem->name)
                                           : std::string("cannot infer type of struct literal behind '&'; write `&Name{...}`"));
                    return nullptr;
                }
                const Type* op_ty = check_expr(node.operand.get(), res);
                if (!op_ty) return nullptr;
                if (op_ty->is_tuple()) {
                    diag_.report_error(expr->span, "cannot take address of multiple-value expression");
                    return nullptr;
                }
                // `&Name{...}` allocates a new struct initialized from the literal.
                if (std::holds_alternative<StructLitExpr>(node.operand->node)) {
                    return res.types.ptr_to(op_ty);
                }
                if (!is_addressable(node.operand.get(), res)) {
                    diag_.report_error(expr->span, "cannot take address of non-addressable expression");
                    return nullptr;
                }
                note_address_taken(node.operand.get(), res);
                return res.types.ptr_to(op_ty);
            }
            if (node.op == TokenKind::Star) {
                const Type* op_ty = check_expr(node.operand.get(), res);
                if (!op_ty) return nullptr;
                if (!op_ty->is_pointer()) {
                    diag_.report_error(expr->span, std::format("cannot dereference non-pointer type '{}'", op_ty->name));
                    return nullptr;
                }
                return op_ty->elem;
            }
            if (node.op == TokenKind::Bang) {
                const Type* op_ty = check_expr(node.operand.get(), res);
                if (!op_ty) return nullptr;
                if (!op_ty->is_bool()) {
                    diag_.report_error(expr->span, std::format("operator '!' requires bool, got '{}'", op_ty->name));
                    return nullptr;
                }
                return res.types.bool_t();
            }
            const Type* op_ty = check_expr(node.operand.get(), res, hint);
            if (!op_ty) return nullptr;
            if (!op_ty->is_plain_numeric()) {
                diag_.report_error(expr->span, std::format("unary arithmetic operator requires numeric type, got '{}'", op_ty->name));
                return nullptr;
            }
            return op_ty;
        } else if constexpr (std::is_same_v<T, BinaryExpr>) {
            // A numeric result context can type the literals in an arithmetic
            // expression. The reconciliation below still prefers a typed operand.
            const Type* l_hint = is_nil_lit(node.lhs.get()) ? nullptr : hint;
            const Type* lty = nullptr;
            const Type* rty = nullptr;
            if (std::holds_alternative<DotIdentExpr>(node.lhs->node)) {
                // `.variant == x` takes its enum type from the other operand.
                rty = check_expr(node.rhs.get(), res);
                lty = check_expr(node.lhs.get(), res, rty);
            } else {
                lty = check_expr(node.lhs.get(), res, l_hint);
                rty = check_expr(node.rhs.get(), res, lty);
            }
            if (!lty || !rty) return nullptr;
            if (lty->is_tuple() || rty->is_tuple()) {
                diag_.report_error(expr->span, "multiple-value expression cannot be used in binary operator");
                return nullptr;
            }

            if (lty != rty) {
                if ((is_untyped_int_lit(node.lhs.get()) && rty->is_plain_numeric()) ||
                    (is_untyped_float_lit(node.lhs.get()) && rty->is_float()) ||
                    (is_nil_lit(node.lhs.get()) && is_nilable_type(rty))) {
                    res.expr_types[node.lhs.get()] = rty;
                    lty = rty;
                } else if ((is_untyped_int_lit(node.rhs.get()) && lty->is_plain_numeric()) ||
                           (is_untyped_float_lit(node.rhs.get()) && lty->is_float()) ||
                           (is_nil_lit(node.rhs.get()) && is_nilable_type(lty))) {
                    res.expr_types[node.rhs.get()] = lty;
                    rty = lty;
                }
            }

            switch (node.op) {
            case TokenKind::AndAnd:
            case TokenKind::OrOr:
                if (!lty->is_bool() || !rty->is_bool()) {
                    diag_.report_error(expr->span, "logical operator requires 'bool' operands");
                    return nullptr;
                }
                return res.types.bool_t();

            case TokenKind::Eq:
            case TokenKind::Neq:
                if (lty != rty) {
                    diag_.report_error(expr->span,
                                       std::format("cannot compare '{}' and '{}'", lty->name, rty->name));
                    return nullptr;
                }
                if (lty->is_slice() || lty->is_map() || lty->is_func()) {
                    // Only allowed when comparing with nil!
                    if (!is_nil_lit(node.lhs.get()) && !is_nil_lit(node.rhs.get())) {
                        diag_.report_error(expr->span,
                                           std::format("type '{}' can only be compared to nil", lty->name));
                        return nullptr;
                    }
                    return res.types.bool_t();
                }
                if (lty->is_payload_enum() && !lty->is_comparable()) {
                    diag_.report_error(expr->span,
                                       std::format("enum '{}' has non-comparable payloads, so its values cannot be compared; "
                                                   "use a switch", lty->name));
                    return nullptr;
                }
                if (lty->is_array() && !lty->is_comparable()) {
                    diag_.report_error(expr->span,
                                       std::format("array '{}' has non-comparable element type '{}', so its values cannot be compared",
                                                   lty->name, lty->elem ? lty->elem->name : "<err>"));
                    return nullptr;
                }
                if (lty->is_user_struct() || lty->is_void()) {
                    diag_.report_error(expr->span,
                                       std::format("operator cannot be applied to type '{}'", lty->name));
                    return nullptr;
                }
                return res.types.bool_t();

            case TokenKind::Lt:
            case TokenKind::Le:
            case TokenKind::Gt:
            case TokenKind::Ge:
                if (lty != rty || !(lty->is_plain_numeric() || lty->is_string())) {
                    diag_.report_error(expr->span,
                                       std::format("relational comparison requires matching numeric or string types, got '{}' and '{}'",
                                                   lty->name, rty->name));
                    return nullptr;
                }
                return res.types.bool_t();

            case TokenKind::Plus:
                if (lty->is_string() && rty->is_string()) {
                    return res.types.string_t();
                }
                if (lty != rty || !lty->is_plain_numeric()) {
                    diag_.report_error(expr->span,
                                       std::format("arithmetic operator requires matching numeric types, got '{}' and '{}'",
                                                   lty->name, rty->name));
                    return nullptr;
                }
                return lty;

            case TokenKind::Minus:
            case TokenKind::Star:
            case TokenKind::Slash:
                if (lty != rty || !lty->is_plain_numeric()) {
                    diag_.report_error(expr->span,
                                       std::format("arithmetic operator requires matching numeric types, got '{}' and '{}'",
                                                   lty->name, rty->name));
                    return nullptr;
                }
                return lty;

            case TokenKind::Percent:
            case TokenKind::Amp:
            case TokenKind::Pipe:
            case TokenKind::Caret:
            case TokenKind::Shl:
            case TokenKind::Shr:
                if (lty != rty || !lty->is_plain_integer()) {
                    diag_.report_error(expr->span,
                                       std::format("integer/bitwise operator requires matching integer types, got '{}' and '{}'",
                                                   lty->name, rty->name));
                    return nullptr;
                }
                return lty;

            default:
                diag_.report_error(expr->span, "unsupported binary operator");
                return nullptr;
            }
        } else if constexpr (std::is_same_v<T, CallExpr>) {
            if (auto ety = try_check_enum_construct(node, expr, hint, res)) {
                return *ety;
            }
            const Type* type = check_call(node, expr, res);
            check_atomic_call(node, expr, res);
            return type;
        } else if constexpr (std::is_same_v<T, FieldExpr>) {
            return check_field(node, expr, res);
        } else if constexpr (std::is_same_v<T, StructLitExpr>) {
            return check_struct_lit(node, expr->span, res, hint);
        } else if constexpr (std::is_same_v<T, SliceLitExpr>) {
            return check_slice_lit(node, expr->span, res, hint);
        } else if constexpr (std::is_same_v<T, ArrayLitExpr>) {
            return check_array_lit(node, expr->span, res);
        } else if constexpr (std::is_same_v<T, SliceConvExpr>) {
            return check_slice_conv(node, expr->span, res);
        } else if constexpr (std::is_same_v<T, MapLitExpr>) {
            return check_map_lit(node, expr->span, res);
        } else if constexpr (std::is_same_v<T, NewExpr>) {
            const Type* inner = resolve_type_expr(node.type.get(), res);
            if (!inner) return nullptr;
            if (inner->is_void()) {
                diag_.report_error(expr->span, "cannot allocate 'void' with new()");
                return nullptr;
            }
            return res.types.ptr_to(inner);
        } else if constexpr (std::is_same_v<T, MakeExpr>) {
            return check_make(node, expr->span, res);
        } else if constexpr (std::is_same_v<T, IndexExpr>) {
            return check_index(node, expr->span, res);
        } else if constexpr (std::is_same_v<T, SliceExpr>) {
            return check_slice_expr(node, expr->span, res);
        } else if constexpr (std::is_same_v<T, FuncLitExpr>) {
            ClosureHint ch;
            const ClosureHint* ch_ptr = nullptr;
            if (hint && hint->is_func()) {
                ch.param_types = hint->func_params;
                ch.has_param_hints = true;
                ch.return_type = hint->func_return;
                ch.has_return_hint = true;
                ch_ptr = &ch;
            }
            return check_func_lit(node, expr, res, ch_ptr);
        } else if constexpr (std::is_same_v<T, DotIdentExpr>) {
            return *try_check_enum_variant(expr, hint, res);
        } else if constexpr (std::is_same_v<T, GenericInstExpr>) {
            return check_generic_inst_expr(node, expr, res, false);
        } else if constexpr (std::is_same_v<T, TryExpr>) {
            if (func_frames_.empty()) {
                diag_.report_error(expr->span, "cannot use 'try' outside of a function");
                return nullptr;
            }
            const Type* op_ty = check_expr(node.operand.get(), res);
            if (!op_ty) return nullptr;

            const Type* err_ty = res.types.error_t();
            if (op_ty == err_ty) {
                if (!check_error_propagation(expr->span, res)) return nullptr;
                return res.types.void_t();
            }
            if (op_ty->is_tuple() && op_ty->tuple_elems.size() >= 2 &&
                op_ty->tuple_elems.back() == err_ty) {
                if (!check_error_propagation(expr->span, res)) return nullptr;
                if (op_ty->tuple_elems.size() == 2) {
                    return op_ty->tuple_elems[0];
                }
                std::vector<const Type*> sub(op_ty->tuple_elems.begin(), op_ty->tuple_elems.end() - 1);
                return res.types.tuple_of(std::move(sub));
            }

            diag_.report_error(expr->span,
                               std::format("operator 'try' requires 'error' or tuple ending in 'error', got '{}'",
                                           op_ty->name));
            return nullptr;
        } else if constexpr (std::is_same_v<T, CatchExpr>) {
            const Type* lhs_ty = check_expr(node.lhs.get(), res);
            if (!lhs_ty) return nullptr;

            const Type* err_ty = res.types.error_t();
            const Type* success_ty = nullptr;
            if (lhs_ty == err_ty) {
                success_ty = res.types.void_t();
            } else if (lhs_ty->is_tuple() && lhs_ty->tuple_elems.size() >= 2 &&
                       lhs_ty->tuple_elems.back() == err_ty) {
                if (lhs_ty->tuple_elems.size() == 2) {
                    success_ty = lhs_ty->tuple_elems[0];
                } else {
                    std::vector<const Type*> sub(lhs_ty->tuple_elems.begin(), lhs_ty->tuple_elems.end() - 1);
                    success_ty = res.types.tuple_of(std::move(sub));
                }
            } else {
                diag_.report_error(node.lhs->span,
                                   std::format("operator 'catch' requires 'error' or tuple ending in 'error', got '{}'",
                                               lhs_ty->name));
                return nullptr;
            }

            CatchExprInfo info;
            info.lhs_type = lhs_ty;
            info.err_binding = node.err_binding;
            res.catch_exprs[expr] = info;

            push_scope();
            if (!info.err_binding.empty() && info.err_binding != "_") {
                declare_local(info.err_binding, err_ty, false, expr, expr->span, res, node.binding_span);
            }
            for (const auto& s : node.handler->stmts) {
                check_stmt(*s, res);
            }
            pop_scope();
            if (!success_ty->is_void() && !block_definitely_diverges(*node.handler, res)) {
                diag_.report_error(node.handler->span,
                                   "'catch' block must terminate with return, break, continue, or panic");
                return nullptr;
            }
            return success_ty;
        } else if constexpr (std::is_same_v<T, OrExpr>) {
            const Type* lhs_ty = check_expr(node.lhs.get(), res);
            if (!lhs_ty) return nullptr;

            OrExprInfo info;
            info.lhs_type = lhs_ty;
            const Type* success_ty = nullptr;
            const Type* err_ty = res.types.error_t();

            bool is_map_lookup = false;
            if (const auto* idx = std::get_if<IndexExpr>(&node.lhs->node)) {
                if (auto bit = res.expr_types.find(idx->base.get());
                    bit != res.expr_types.end() && bit->second && bit->second->is_map()) {
                    is_map_lookup = true;
                }
            }

            if (is_map_lookup) {
                info.kind = OrKind::MapLookup;
                success_ty = lhs_ty;
            } else if (lhs_ty->is_pointer()) {
                info.kind = OrKind::Ptr;
                success_ty = lhs_ty;
            } else if (lhs_ty->is_bool()) {
                info.kind = OrKind::Bool;
                success_ty = res.types.void_t();
            } else if (lhs_ty->is_tuple() && lhs_ty->tuple_elems.size() >= 2 &&
                       lhs_ty->tuple_elems.back()->is_bool()) {
                info.kind = OrKind::Bool;
                if (lhs_ty->tuple_elems.size() == 2) {
                    success_ty = lhs_ty->tuple_elems[0];
                } else {
                    std::vector<const Type*> sub(lhs_ty->tuple_elems.begin(), lhs_ty->tuple_elems.end() - 1);
                    success_ty = res.types.tuple_of(std::move(sub));
                }
            } else if (lhs_ty == err_ty ||
                       (lhs_ty->is_tuple() && lhs_ty->tuple_elems.size() >= 2 &&
                        lhs_ty->tuple_elems.back() == err_ty)) {
                diag_.report_error(node.lhs->span,
                                   std::format("operator 'or' cannot be used on '{}'; use 'catch' or 'try'",
                                               lhs_ty->name));
                return nullptr;
            } else {
                diag_.report_error(node.lhs->span,
                                   std::format("operator 'or' requires 'bool', a tuple ending in 'bool', a pointer, or a map lookup, got '{}'",
                                               lhs_ty->name));
                return nullptr;
            }

            if (node.fallback_block) {
                res.or_exprs[expr] = info;
                push_scope();
                for (const auto& s : node.fallback_block->stmts) {
                    check_stmt(*s, res);
                }
                pop_scope();
                if (!success_ty->is_void() && !block_definitely_diverges(*node.fallback_block, res)) {
                    diag_.report_error(node.fallback_block->span,
                                       "'or' block must terminate with return, break, continue, or panic");
                    return nullptr;
                }
                return success_ty;
            }

            res.or_exprs[expr] = info;
            const Type* fb_hint = success_ty->is_void() ? nullptr : success_ty;
            const Type* fb_ty = check_expr(node.fallback_expr.get(), res, fb_hint);
            if (!fb_ty) return nullptr;

            bool is_panic = false;
            if (const auto* ce = std::get_if<CallExpr>(&node.fallback_expr->node)) {
                if (auto cit = res.calls.find(ce); cit != res.calls.end()) {
                    is_panic = (cit->second.kind == ResolvedCall::Kind::BuiltinPanic);
                }
            }
            if (is_panic) {
                return success_ty;
            }
            if (success_ty->is_void()) {
                diag_.report_error(node.fallback_expr->span,
                                   "'or' on void-yielding expression requires a block or panic");
                return nullptr;
            }
            if (success_ty->is_tuple()) {
                if (fb_ty != success_ty) {
                    diag_.report_error(node.fallback_expr->span,
                                       std::format("cannot use '{}' as 'or' fallback for '{}'",
                                                   fb_ty->name, success_ty->name));
                    return nullptr;
                }
                return success_ty;
            }
            if (!is_assignable(success_ty, node.fallback_expr.get(), res)) {
                diag_.report_error(node.fallback_expr->span,
                                   std::format("cannot use '{}' as 'or' fallback for '{}'",
                                               fb_ty->name, success_ty->name));
                return nullptr;
            }
            return success_ty;
        }
        return nullptr;
    }, expr->node);

    res.expr_types[expr] = ty;
    return ty;
}

const Type* TypeChecker::check_field(const FieldExpr& field, const Expr* field_expr, SemaResult& res) {
    if (auto cty = try_check_comptime_field(field, field_expr, res)) {
        return *cty;
    }
    if (auto ety = try_check_enum_variant(field_expr, nullptr, res)) {
        return *ety;
    }
    // Check for package-qualified global/const/function: pkg.symbol
    if (const auto* pkg_id_expr = std::get_if<IdentExpr>(&field.base->node)) {
        if (!lookup_var(pkg_id_expr->name).has_value()) {
            if (auto dep_id = lookup_import(pkg_id_expr->name)) {
                const PackageSema& dep = res.packages[*dep_id];
                if (auto git = dep.globals.find(field.field); git != dep.globals.end()) {
                    if (!git->second.is_public) {
                        diag_.report_error(field_expr->span,
                                           std::format("cannot access private symbol '{}.{}'",
                                                       pkg_id_expr->name, field.field));
                        return nullptr;
                    }
                    res.qualified_globals[&field] = git->second;
                    return git->second.type;
                }
                if (auto fit = dep.funcs.find(field.field); fit != dep.funcs.end()) {
                    const FuncDecl* fn = fit->second;
                    const FuncSig& sig = res.func_sigs.at(fn);
                    if (!sig.is_public) {
                        diag_.report_error(field_expr->span,
                                           std::format("cannot access private function '{}.{}'",
                                                       pkg_id_expr->name, field.field));
                        return nullptr;
                    }
                    if (sig.is_intrinsic) {
                        diag_.report_error(field_expr->span,
                                           std::format("cannot use compiler intrinsic '{}.{}' as a value",
                                                       pkg_id_expr->name, field.field));
                        return nullptr;
                    }
                    res.func_values[field_expr] = fn;
                    return res.types.func_of(sig.params, sig.return_type, sig.is_variadic);
                }
                if (dep.generic_funcs.contains(field.field)) {
                    diag_.report_error(field_expr->span,
                                       std::format("generic function '{}.{}' requires explicit type arguments when used as a value",
                                                   pkg_id_expr->name, field.field));
                    return nullptr;
                }
                diag_.report_error(field_expr->span,
                                   std::format("package '{}' has no symbol '{}'",
                                               pkg_id_expr->name, field.field));
                return nullptr;
            }
        }
    }

    const Type* base_ty = check_expr(field.base.get(), res);
    if (!base_ty) return nullptr;

    bool auto_deref = false;
    const Type* st_ty = base_ty;
    if (base_ty->is_pointer()) {
        auto_deref = true;
        st_ty = base_ty->elem;
    }
    if (!st_ty || !st_ty->can_have_methods()) {
        diag_.report_error(field_expr->span,
                           std::format("cannot access field '{}' on non-struct type '{}'",
                                       field.field, base_ty->name));
        return nullptr;
    }
    const bool is_enum = st_ty->is_enum();
    const std::string_view kind_word = is_enum ? "enum" : "struct";
    const size_t owner_pkg_id = st_ty->type_owner_pkg_id();
    if (st_ty->is_user_struct()) {
        const StructInfo* sinfo = st_ty->struct_info;
        if (auto it = sinfo->field_map.find(field.field); it != sinfo->field_map.end()) {
            size_t idx = it->second;
            if (owner_pkg_id != current_pkg_id_ && !sinfo->fields[idx].is_public) {
                diag_.report_error(field_expr->span,
                                   std::format("cannot access private field '{}' of struct '{}'",
                                               field.field, st_ty->name));
            }
            res.fields[&field] = ResolvedField{st_ty, idx, auto_deref};
            if (auto bit = res.comptime_expr_values.find(field.base.get()); bit != res.comptime_expr_values.end()) {
                if (idx < bit->second.struct_fields.size()) {
                    res.comptime_expr_values[field_expr] = bit->second.struct_fields[idx];
                }
            }
            return sinfo->fields[idx].type;
        }
    }
    const auto& methods = st_ty->type_methods();
    if (auto mit = methods.find(field.field); mit != methods.end()) {
        const FuncDecl* mfn = mit->second;
        const FuncSig& sig = res.func_sigs.at(mfn);
        if (!sig.receiver_type) return nullptr; // unresolvable receiver, already reported
        if (owner_pkg_id != current_pkg_id_ && !sig.is_public) {
            diag_.report_error(field_expr->span,
                               std::format("cannot access private method '{}' of {} '{}'",
                                           field.field, kind_word, st_ty->name));
        }
        bool m_auto_addr = false;
        bool m_auto_deref = false;
        if (sig.receiver_type->is_pointer() && !base_ty->is_pointer()) {
            if (!is_addressable(field.base.get(), res)) {
                diag_.report_error(field.base->span,
                                   std::format("cannot bind pointer method '{}' on non-addressable value", field.field));
                return nullptr;
            }
            m_auto_addr = true;
            note_address_taken(field.base.get(), res);
        } else if (!sig.receiver_type->is_pointer() && base_ty->is_pointer()) {
            m_auto_deref = true;
        }
        res.bound_methods[&field] = BoundMethodInfo{mfn, m_auto_addr, m_auto_deref};
        return res.types.func_of(sig.params, sig.return_type, sig.is_variadic);
    }
    if (generic_methods_.contains(std::make_pair(st_ty, field.field))) {
        diag_.report_error(field_expr->span,
                           std::format("generic method '{}' requires explicit type arguments when used as a value",
                                       field.field));
        return nullptr;
    }
    if (is_enum && field.field == "name") {
        diag_.report_error(field_expr->span, "built-in enum method 'name' must be called as 'name()'");
        return nullptr;
    }
    diag_.report_error(field_expr->span,
                       is_enum
                           ? std::format("enum '{}' has no method '{}'", st_ty->name, field.field)
                           : std::format("struct '{}' has no field or method '{}'", st_ty->name, field.field));
    return nullptr;
}

namespace {

// Reports whether an index or bound may be a constant, which is checked against an array's length.
bool may_be_const_index(const Expr* e) noexcept {
    if (e == nullptr) return false;
    if (std::holds_alternative<IntLitExpr>(e->node) || std::holds_alternative<IdentExpr>(e->node)) {
        return true;
    }
    if (const auto* un = std::get_if<UnaryExpr>(&e->node)) {
        return (un->op == TokenKind::Minus || un->op == TokenKind::Plus) && may_be_const_index(un->operand.get());
    }
    if (const auto* bin = std::get_if<BinaryExpr>(&e->node)) {
        return may_be_const_index(bin->lhs.get()) && may_be_const_index(bin->rhs.get());
    }
    return false;
}

} // namespace

// Returns the value of a constant index or bound, or nullopt if it is not constant.
std::optional<int64_t> TypeChecker::const_index_value(const Expr* e, SemaResult& res) {
    if (!may_be_const_index(e)) return std::nullopt;
    const Type* checked = res.expr_types.contains(e) ? res.expr_types.at(e) : nullptr;
    auto value = eval_const_expr(e, checked, res, false);
    if (checked != nullptr) res.expr_types[e] = checked;
    if (!value || value->type == nullptr || !value->type->is_plain_integer()) return std::nullopt;
    if (value->type->is_signed()) return value->i64_val;
    return value->u64_val > static_cast<uint64_t>(INT64_MAX) ? INT64_MAX : static_cast<int64_t>(value->u64_val);
}

const Type* TypeChecker::check_index(const IndexExpr& idx, SourceSpan span, SemaResult& res) {
    const Type* base_ty = check_expr(idx.base.get(), res);
    if (!base_ty) return nullptr;

    if (base_ty->is_array()) {
        const Type* it = check_expr(idx.index.get(), res, res.types.i64_t());
        if (it && !it->is_plain_integer()) {
            diag_.report_error(idx.index->span,
                               std::format("array index must be integer, got '{}'", it->name));
        } else if (const auto index = const_index_value(idx.index.get(), res);
                   index && (*index < 0 || static_cast<uint64_t>(*index) >= base_ty->array_len)) {
            diag_.report_error(idx.index->span,
                               std::format("index {} is out of range for '{}'", *index, base_ty->name));
        }
        return base_ty->elem;
    }

    if (base_ty->is_slice()) {
        const Type* it = check_expr(idx.index.get(), res, res.types.i64_t());
        if (it && !it->is_plain_integer()) {
            diag_.report_error(idx.index->span,
                               std::format("slice index must be integer, got '{}'", it->name));
        }
        return base_ty->elem;
    }
    if (base_ty->is_string()) {
        const Type* it = check_expr(idx.index.get(), res, res.types.i64_t());
        if (it && !it->is_plain_integer()) {
            diag_.report_error(idx.index->span,
                               std::format("str index must be integer, got '{}'", it->name));
        }
        return res.types.u8_t();
    }
    if (base_ty->is_map()) {
        const Type* kt = check_expr(idx.index.get(), res, base_ty->key);
        if (kt && !is_assignable(base_ty->key, idx.index.get(), res)) {
            diag_.report_error(idx.index->span,
                               std::format("cannot use '{}' as map key of type '{}'", kt->name, base_ty->key->name));
        }
        return base_ty->val;
    }

    diag_.report_error(span, std::format("cannot index into type '{}'", base_ty->name));
    return nullptr;
}

const Type* TypeChecker::check_slice_expr(const SliceExpr& sl, SourceSpan span, SemaResult& res) {
    const Type* base_ty = check_expr(sl.base.get(), res);
    if (!base_ty) return nullptr;
    if (!base_ty->is_slice() && !base_ty->is_string() && !base_ty->is_array()) {
        diag_.report_error(span, std::format("cannot slice type '{}'", base_ty->name));
        return nullptr;
    }
    if (base_ty->is_array()) {
        if (!is_addressable(sl.base.get(), res)) {
            diag_.report_error(span, std::format("cannot slice a '{}' value that is not addressable; "
                                                 "store it in a variable first", base_ty->name));
            return nullptr;
        }
        note_address_taken(sl.base.get(), res);
    }
    if (sl.low) {
        const Type* lt = check_expr(sl.low.get(), res, res.types.i64_t());
        if (lt && !lt->is_plain_integer()) {
            diag_.report_error(sl.low->span, "slice low bound must be integer");
        }
    }
    if (sl.high) {
        const Type* ht = check_expr(sl.high.get(), res, res.types.i64_t());
        if (ht && !ht->is_plain_integer()) {
            diag_.report_error(sl.high->span, "slice high bound must be integer");
        }
    }
    if (base_ty->is_array()) {
        const auto low = sl.low ? const_index_value(sl.low.get(), res) : std::optional<int64_t>(0);
        const auto high = sl.high ? const_index_value(sl.high.get(), res)
                                  : std::optional<int64_t>(static_cast<int64_t>(base_ty->array_len));
        for (const auto& [bound, expr] : {std::pair(low, sl.low.get()), std::pair(high, sl.high.get())}) {
            if (expr && bound && (*bound < 0 || static_cast<uint64_t>(*bound) > base_ty->array_len)) {
                diag_.report_error(expr->span,
                                   std::format("slice bound {} is out of range for '{}'", *bound, base_ty->name));
                return res.types.slice_of(base_ty->elem);
            }
        }
        if (low && high && *low > *high) {
            diag_.report_error(span, std::format("invalid slice bounds {}:{}", *low, *high));
        }
        return res.types.slice_of(base_ty->elem);
    }
    return base_ty;
}

} // namespace baf_lang
