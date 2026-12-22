#include "sema/typechecker_internal.hpp"
#include "ast/ast_clone.hpp"

#include <algorithm>
#include <format>
#include <type_traits>
#include <utility>

namespace baf_lang {

namespace {

bool is_integer_only_assign_op(TokenKind op) noexcept {
    switch (op) {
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

} // namespace

using sema_detail::is_nil_lit;

void TypeChecker::check_stmt(const Stmt& stmt, SemaResult& res) {
    std::visit([&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, std::unique_ptr<BlockStmt>>) {
            check_block(*node, res);
        } else if constexpr (std::is_same_v<T, VarStmt>) {
            const Type* decl_ty = node.type ? resolve_type_expr(node.type.get(), res) : nullptr;
            if (decl_ty && decl_ty->is_tuple()) {
                diag_.report_error(stmt.span, "variable cannot have tuple type");
                return;
            }
            const Type* init_ty = node.init ? check_expr(node.init.get(), res, decl_ty) : nullptr;
            if (init_ty && init_ty->is_tuple()) {
                diag_.report_error(stmt.span, "cannot assign multiple values to a single variable");
                return;
            }
            if (decl_ty && decl_ty->is_void()) {
                diag_.report_error(stmt.span, "variable cannot have type 'void'");
                return;
            }
            if (decl_ty && node.init && init_ty && !is_assignable(decl_ty, node.init.get(), res)) {
                diag_.report_error(stmt.span,
                                   std::format("cannot assign '{}' to variable '{}' of type '{}'",
                                               init_ty->name, node.name, decl_ty->name));
            }
            const Type* final_ty = decl_ty ? decl_ty : init_ty;
            if (final_ty && final_ty->is_nil()) {
                diag_.report_error(stmt.span, "cannot infer type from 'nil'");
                return;
            }
            if (final_ty) {
                declare_local(node.name, final_ty, false, &stmt, stmt.span, res, node.name_span);
                res.stmt_types[&stmt] = final_ty;
            }
        } else if constexpr (std::is_same_v<T, ConstStmt>) {
            const Type* decl_ty = node.type ? resolve_type_expr(node.type.get(), res) : nullptr;
            if (decl_ty && decl_ty->is_tuple()) {
                diag_.report_error(stmt.span, "constant cannot have tuple type");
                return;
            }
            const Type* init_ty = check_expr(node.init.get(), res, decl_ty);
            if (init_ty && init_ty->is_tuple()) {
                diag_.report_error(stmt.span, "cannot initialize constant with multiple values");
                return;
            }
            if (decl_ty && init_ty && !is_assignable(decl_ty, node.init.get(), res)) {
                diag_.report_error(stmt.span,
                                   std::format("cannot initialize const '{}' of type '{}' with '{}'",
                                               node.name, decl_ty->name, init_ty->name));
            }
            const Type* final_ty = decl_ty ? decl_ty : init_ty;
            if (final_ty) {
                // Evaluated before the declaration, since the initializer can use an outer constant of the same name
                std::optional<ConstVal> cv;
                if (node.name != "_") cv = eval_const_expr(node.init.get(), final_ty, res, false);
                const bool declared = declare_local(node.name, final_ty, true, &stmt, stmt.span, res, node.name_span);
                res.stmt_types[&stmt] = final_ty;
                if (cv && declared) {
                    const_value_scopes_.back()[node.name] = *cv;
                    res.comptime_expr_values[node.init.get()] = std::move(*cv);
                }
            }
        } else if constexpr (std::is_same_v<T, ShortVarStmt>) {
            if (node.name == "_") {
                diag_.report_error(stmt.span, "no new variables on left side of ':='");
                return;
            }
            const Type* init_ty = check_expr(node.init.get(), res);
            if (!init_ty) return;
            if (init_ty->is_void()) {
                diag_.report_error(stmt.span, "cannot assign void value to variable");
                return;
            }
            if (init_ty->is_tuple()) {
                diag_.report_error(stmt.span, "cannot assign multiple values to a single variable");
                return;
            }
            if (init_ty->is_nil()) {
                diag_.report_error(stmt.span, "cannot infer type from 'nil' in ':='");
                return;
            }
            if (auto eit = pending_enum_bindings_.find(&stmt); eit != pending_enum_bindings_.end()) {
                // `case .name(v):` binds the payload of the variant it matches.
                const auto [enum_ty, index] = eit->second;
                init_ty = enum_ty->enum_info->variants[index].payload;
                pending_enum_bindings_.erase(eit);
                res.enum_payload_bindings[&stmt] = {enum_ty, index};
            }
            TypeSwitchState* ts_owner = nullptr;
            bool track_unused = true;
            if (auto bit = pending_type_switch_bindings_.find(&stmt); bit != pending_type_switch_bindings_.end()) {
                if (bit->second != nullptr) {
                    // A `switch type` case that lists one type binds the value as that type.
                    init_ty = bit->second;
                    res.type_switch_bindings[&stmt] = init_ty;
                }
                pending_type_switch_bindings_.erase(bit);
                track_unused = false;
                ts_owner = type_switch_;
                if (ts_owner != nullptr) {
                    ts_owner->bind_name = node.name;
                    if (!ts_owner->has_bind_span) {
                        ts_owner->bind_span = stmt.span;
                        ts_owner->has_bind_span = true;
                    }
                }
            }
            declare_local(node.name, init_ty, false, &stmt, stmt.span, res, node.name_span, track_unused, ts_owner);
            res.stmt_types[&stmt] = init_ty;
        } else if constexpr (std::is_same_v<T, CommaOkStmt>) {
            const Type* mty = check_expr(node.map_expr.get(), res);
            if (!mty) return;
            if (!mty->is_map()) {
                diag_.report_error(node.map_expr->span,
                                   std::format("comma-ok lookup requires map, got '{}'", mty->name));
                return;
            }
            const Type* kty = check_expr(node.key_expr.get(), res, mty->key);
            if (kty && !is_assignable(mty->key, node.key_expr.get(), res)) {
                diag_.report_error(node.key_expr->span,
                                   std::format("cannot use '{}' as map key of type '{}'", kty->name, mty->key->name));
            }
            res.stmt_types[&stmt] = mty->val;
            if (node.is_short_decl) {
                if (node.val_name == "_" && node.ok_name == "_") {
                    diag_.report_error(stmt.span, "no new variables on left side of ':='");
                    return;
                }
                if (node.val_name != "_") {
                    declare_local(node.val_name, mty->val, false, &stmt, stmt.span, res, node.val_span);
                }
                if (node.ok_name != "_") {
                    declare_local(node.ok_name, res.types.bool_t(), false, &stmt, stmt.span, res, node.ok_span);
                }
            } else {
                if (node.val_name != "_") {
                    auto ve = lookup_var(node.val_name);
                    if (ve) record_editor_hover(res, node.val_span, ve->type, node.val_name);
                    if (!ve) {
                        diag_.report_error(stmt.span, std::format("undefined identifier '{}'", node.val_name));
                    } else if (ve->is_const || ve->type != mty->val) {
                        diag_.report_error(stmt.span,
                                           std::format("cannot assign '{}' to '{}'", mty->val->name, node.val_name));
                    }
                }
                if (node.ok_name != "_") {
                    auto oe = lookup_var(node.ok_name);
                    if (oe) record_editor_hover(res, node.ok_span, oe->type, node.ok_name);
                    if (!oe) {
                        diag_.report_error(stmt.span, std::format("undefined identifier '{}'", node.ok_name));
                    } else if (oe->is_const || !oe->type->is_bool()) {
                        diag_.report_error(stmt.span,
                                           std::format("cannot assign 'bool' to '{}'", node.ok_name));
                    }
                }
            }
        } else if constexpr (std::is_same_v<T, MultiAssignStmt>) {
            check_multi_assign(node, stmt, res);
        } else if constexpr (std::is_same_v<T, AssignStmt>) {
            if (const auto* id = std::get_if<IdentExpr>(&node.target->node); id && id->name == "_") {
                if (node.op != TokenKind::Assign) {
                    diag_.report_error(stmt.span, "cannot use compound assignment with '_'");
                    return;
                }
                const Type* rhs_ty = check_expr(node.value.get(), res);
                if (rhs_ty && rhs_ty->is_void()) {
                    diag_.report_error(stmt.span, "cannot assign void value to '_'");
                } else if (rhs_ty && rhs_ty->is_tuple()) {
                    diag_.report_error(stmt.span, "cannot assign multiple values to single '_'");
                }
                return;
            }
            const Expr* saved_suppress = suppress_use_ident_;
            if (std::holds_alternative<IdentExpr>(node.target->node)) {
                suppress_use_ident_ = node.target.get();
            }
            const Type* lhs_ty = check_expr(node.target.get(), res);
            suppress_use_ident_ = saved_suppress;
            const Type* rhs_ty = check_expr(node.value.get(), res, lhs_ty);
            if (!lhs_ty || !rhs_ty) return;
            if (rhs_ty->is_tuple()) {
                diag_.report_error(stmt.span, "cannot assign multiple values to a single target");
                return;
            }
            if (!is_lvalue(node.target.get(), res)) {
                diag_.report_error(node.target->span, "expression is not assignable");
                return;
            }
            if (node.op == TokenKind::Assign) {
                if (!is_assignable(lhs_ty, node.value.get(), res)) {
                    diag_.report_error(stmt.span,
                                       std::format("cannot assign '{}' to '{}'", rhs_ty->name, lhs_ty->name));
                }
            } else if (node.op == TokenKind::PlusAssign && lhs_ty->is_string()) {
                if (!is_assignable(lhs_ty, node.value.get(), res)) {
                    diag_.report_error(stmt.span,
                                       std::format("mismatched types '{}' and '{}' in assignment",
                                                   lhs_ty->name, rhs_ty->name));
                }
            } else {
                if (!lhs_ty->is_plain_numeric()) {
                    diag_.report_error(stmt.span, "compound assignment requires numeric type");
                    return;
                }
                if (is_integer_only_assign_op(node.op) && !lhs_ty->is_plain_integer()) {
                    diag_.report_error(stmt.span, std::format("'{}' requires integer type", token_kind_name(node.op)));
                    return;
                }
                if (!is_assignable(lhs_ty, node.value.get(), res)) {
                    diag_.report_error(stmt.span,
                                       std::format("mismatched types '{}' and '{}' in assignment",
                                                   lhs_ty->name, rhs_ty->name));
                }
            }
        } else if constexpr (std::is_same_v<T, IncDecStmt>) {
            const Expr* saved_suppress = suppress_use_ident_;
            if (std::holds_alternative<IdentExpr>(node.target->node)) {
                suppress_use_ident_ = node.target.get();
            }
            const Type* ty = check_expr(node.target.get(), res);
            suppress_use_ident_ = saved_suppress;
            if (!ty) return;
            if (!is_lvalue(node.target.get(), res)) {
                diag_.report_error(node.target->span, "operand of '++'/'--' must be assignable");
            } else if (!ty->is_plain_numeric()) {
                diag_.report_error(node.target->span, "operand of '++'/'--' must be numeric");
            }
        } else if constexpr (std::is_same_v<T, IfStmt>) {
            push_scope();
            if (node.init) {
                check_stmt(*node.init, res);
            }
            const Type* cond_ty = check_expr(node.cond.get(), res);
            if (cond_ty && !cond_ty->is_bool()) {
                diag_.report_error(node.cond->span,
                                   std::format("non-boolean condition of type '{}' in if statement", cond_ty->name));
            }
            check_block(*node.then_block, res);
            if (node.else_stmt) {
                check_stmt(*node.else_stmt, res);
            }
            pop_scope();
        } else if constexpr (std::is_same_v<T, ForStmt>) {
            push_scope();
            if (node.init) {
                check_stmt(*node.init, res);
            }
            if (node.cond) {
                const Type* cond_ty = check_expr(node.cond.get(), res);
                if (cond_ty && !cond_ty->is_bool()) {
                    diag_.report_error(node.cond->span,
                                       std::format("non-boolean condition of type '{}' in for loop", cond_ty->name));
                }
            }
            if (node.post) {
                check_stmt(*node.post, res);
            }
            ++func_frames_.back().loop_depth;
            check_block(*node.body, res);
            --func_frames_.back().loop_depth;
            pop_scope();
        } else if constexpr (std::is_same_v<T, ForRangeStmt>) {
            const Type* iter_ty = check_expr(node.iterable.get(), res);
            if (!iter_ty) return;
            if (node.is_try && !iter_ty->is_func()) {
                diag_.report_error(node.iterable->span,
                                   std::format("'try for' requires a push iterator that returns 'error', got '{}'",
                                               iter_ty->name));
                return;
            }
            const Type* k_ty = nullptr;
            const Type* v_ty = nullptr;
            bool is_push_iter = false;
            if (iter_ty->is_slice() || iter_ty->is_array()) {
                k_ty = res.types.i64_t();
                v_ty = iter_ty->elem;
            } else if (iter_ty->is_map()) {
                k_ty = iter_ty->key;
                v_ty = iter_ty->val;
            } else if (iter_ty->is_string()) {
                k_ty = res.types.i64_t();
                v_ty = res.types.u8_t();
            } else if (iter_ty->is_plain_integer()) {
                if (node.val_name.has_value()) {
                    diag_.report_error(stmt.span, "integer range allows at most 1 iteration variable");
                    return;
                }
                k_ty = iter_ty;
            } else if (iter_ty->is_func()) {
                const bool fallible = iter_ty->func_return == res.types.error_t();
                const bool valid_sig =
                    !iter_ty->func_variadic && iter_ty->func_return != nullptr &&
                    (iter_ty->func_return->is_void() || fallible) &&
                    iter_ty->func_params.size() == 1 && iter_ty->func_params[0] != nullptr &&
                    iter_ty->func_params[0]->is_func() && !iter_ty->func_params[0]->func_variadic &&
                    iter_ty->func_params[0]->func_return != nullptr && iter_ty->func_params[0]->func_return->is_bool() &&
                    iter_ty->func_params[0]->func_params.size() <= 2;
                if (!valid_sig) {
                    diag_.report_error(node.iterable->span,
                                       std::format("cannot range over function of type '{}'", iter_ty->name));
                    return;
                }
                if (node.is_try && !fallible) {
                    diag_.report_error(node.iterable->span,
                                       std::format("'try for' requires a push iterator that returns 'error', got '{}'",
                                                   iter_ty->name));
                    return;
                }
                if (!node.is_try && fallible) {
                    diag_.report_error(node.iterable->span,
                                       std::format("range over '{}' can fail; use 'try for' to propagate its error",
                                                   iter_ty->name));
                    return;
                }
                if (node.is_try && !check_error_propagation(stmt.span, res)) return;
                const auto& yield_params = iter_ty->func_params[0]->func_params;
                const size_t var_count = (node.has_key ? 1 : 0) + (node.val_name.has_value() ? 1 : 0);
                if (var_count > yield_params.size()) {
                    diag_.report_error(stmt.span,
                                       std::format("range over '{}' allows at most {} iteration variable(s), got {}",
                                                   iter_ty->name, yield_params.size(), var_count));
                    return;
                }
                if (!yield_params.empty()) k_ty = yield_params[0];
                if (yield_params.size() >= 2) v_ty = yield_params[1];
                is_push_iter = true;
            } else {
                diag_.report_error(node.iterable->span,
                                   std::format("cannot range over type '{}'", iter_ty->name));
                return;
            }
            res.stmt_types[&stmt] = iter_ty;
            push_scope();
            if (is_push_iter) {
                func_frames_.back().push_iter_frames.push_back(
                    PushIterFrame{&stmt, scopes_.size() - 1, {}, {}, false, false});
            }
            if (node.has_key && node.key_name != "_") {
                declare_local(node.key_name, k_ty, false, &stmt, stmt.span, res, node.key_span);
            }
            if (node.val_name.has_value() && *node.val_name != "_") {
                // Separate key vs val decl identity using &node.val_name as unique decl_node for val.
                declare_local(*node.val_name, v_ty, false, &node.val_name, stmt.span, res, node.val_span);
            }
            ++func_frames_.back().loop_depth;
            check_block(*node.body, res);
            --func_frames_.back().loop_depth;
            if (is_push_iter) {
                auto pif = std::move(func_frames_.back().push_iter_frames.back());
                func_frames_.back().push_iter_frames.pop_back();
                res.push_iters[&stmt] = PushIterInfo{iter_ty, std::move(pif.captures), pif.may_return, pif.has_defer};
            }
            pop_scope();
        } else if constexpr (std::is_same_v<T, SwitchStmt>) {
            check_switch_stmt(node, stmt, res);
        } else if constexpr (std::is_same_v<T, DeferStmt>) {
            for (auto& pif : func_frames_.back().push_iter_frames) {
                pif.has_defer = true;
            }
            check_delayed_call(*node.call, "defer", res);
        } else if constexpr (std::is_same_v<T, ReturnStmt>) {
            auto& frame = func_frames_.back();
            for (auto& pif : frame.push_iter_frames) {
                pif.may_return = true;
            }
            if (frame.infer_return_type && !frame.saw_return) {
                frame.saw_return = true;
                if (node.values.empty()) {
                    frame.return_type = res.types.void_t();
                } else if (node.values.size() == 1) {
                    const Type* vty = check_expr(node.values[0].get(), res);
                    // Checking a nested lambda may reallocate func_frames_.
                    auto& return_type = func_frames_.back().return_type;
                    if (vty && vty->is_nil()) {
                        diag_.report_error(node.values[0]->span, "cannot infer return type for closure returning 'nil'");
                        return_type = res.types.void_t();
                    } else {
                        return_type = vty ? vty : res.types.void_t();
                    }
                } else {
                    std::vector<const Type*> elems;
                    elems.reserve(node.values.size());
                    bool ok = true;
                    for (const auto& v : node.values) {
                        const Type* vty = check_expr(v.get(), res);
                        if (!vty) {
                            ok = false;
                            continue;
                        }
                        if (vty->is_nil()) {
                            diag_.report_error(v->span, "cannot infer return type for closure returning 'nil'");
                            ok = false;
                        } else if (vty->is_void() || vty->is_tuple()) {
                            diag_.report_error(v->span, std::format("invalid closure return element type '{}'", vty->name));
                            ok = false;
                        }
                        elems.push_back(vty);
                    }
                    func_frames_.back().return_type =
                        (ok && !elems.empty()) ? res.types.tuple_of(std::move(elems)) : res.types.void_t();
                }
                return;
            }
            const Type* expected = frame.return_type;
            if (expected == nullptr || expected->is_void()) {
                if (node.values.size() > 1) {
                    diag_.report_error(stmt.span, "void function cannot return multiple values");
                } else if (node.values.size() == 1) {
                    const Type* val_ty = check_expr(node.values[0].get(), res);
                    if (val_ty && !val_ty->is_void()) {
                        diag_.report_error(stmt.span,
                                           std::format("cannot return '{}' from function returning 'void'",
                                                       val_ty->name));
                    }
                }
            } else if (expected->is_tuple()) {
                if (node.values.empty()) {
                    diag_.report_error(stmt.span,
                                       std::format("expected {} return values of type '{}'",
                                                   expected->tuple_elems.size(), expected->name));
                } else if (node.values.size() == 1 && node.values.size() != expected->tuple_elems.size()) {
                    const Type* vty = check_expr(node.values[0].get(), res, expected);
                    bool compatible = vty == expected;
                    if (!compatible && vty && vty->is_tuple() &&
                        vty->tuple_elems.size() == expected->tuple_elems.size()) {
                        compatible = true;
                        for (size_t i = 0; i < vty->tuple_elems.size(); ++i) {
                            if (vty->tuple_elems[i] == expected->tuple_elems[i]) continue;
                            if (expected->tuple_elems[i]->is_any()) {
                                coerce_tuple_element_to_any(node.values[0].get(), i, res);
                            } else {
                                compatible = false;
                            }
                        }
                    }
                    if (vty && !compatible) {
                        diag_.report_error(stmt.span,
                                           std::format("cannot return '{}' from function returning '{}'",
                                                       vty->name, expected->name));
                    }
                } else if (node.values.size() != expected->tuple_elems.size()) {
                    diag_.report_error(stmt.span,
                                       std::format("expected {} return values, got {}",
                                                   expected->tuple_elems.size(), node.values.size()));
                } else {
                    for (size_t i = 0; i < node.values.size(); ++i) {
                        const Type* elem_exp = expected->tuple_elems[i];
                        const Type* vty = check_expr(node.values[i].get(), res, elem_exp);
                        if (vty && !is_assignable(elem_exp, node.values[i].get(), res)) {
                            diag_.report_error(node.values[i]->span,
                                               std::format("cannot return '{}' as return value {} of type '{}'",
                                                           vty->name, i + 1, elem_exp->name));
                        }
                    }
                }
            } else {
                if (node.values.empty()) {
                    diag_.report_error(stmt.span,
                                       std::format("expected return value of type '{}'", expected->name));
                } else if (node.values.size() > 1) {
                    diag_.report_error(stmt.span,
                                       std::format("function returns 1 value of type '{}', got {}",
                                                   expected->name, node.values.size()));
                } else {
                    const Type* val_ty = check_expr(node.values[0].get(), res, expected);
                    if (val_ty && !is_assignable(expected, node.values[0].get(), res)) {
                        diag_.report_error(stmt.span,
                                           std::format("cannot return '{}' from function returning '{}'",
                                                       val_ty->name, expected->name));
                    }
                }
            }
        } else if constexpr (std::is_same_v<T, BreakStmt>) {
            if (func_frames_.back().loop_depth == 0 && func_frames_.back().switch_depth == 0) {
                diag_.report_error(stmt.span, "'break' outside of loop or switch");
            }
        } else if constexpr (std::is_same_v<T, ContinueStmt>) {
            if (func_frames_.back().loop_depth == 0) {
                diag_.report_error(stmt.span, "'continue' outside of loop");
            }
        } else if constexpr (std::is_same_v<T, ComptimeIfStmt>) {
            check_comptime_if(node, stmt, res);
        } else if constexpr (std::is_same_v<T, ComptimeForStmt>) {
            check_comptime_for(node, stmt, res);
        } else if constexpr (std::is_same_v<T, ExprStmt>) {
            check_expr(node.expr.get(), res);
        }
    }, stmt.node);
}

void TypeChecker::expand_switch_clauses(const std::vector<SwitchClauseVariant>& clauses,
                                          const Type* tag_ty, bool& seen_default,
                                          SemaResult::ResolvedSwitchCases& out, SemaResult& res) {
    for (const auto& clause : clauses) {
        if (const auto* sc = std::get_if<SwitchCase>(&clause)) {
            if (sc->is_default) {
                if (seen_default) {
                    diag_.report_error(sc->span, "multiple default cases in switch statement");
                }
                seen_default = true;
            } else if (type_switch_ != nullptr) {
                check_type_switch_case(*sc, res);
            } else if (tag_ty != nullptr && tag_ty->is_enum()) {
                check_enum_case(*sc, tag_ty, res);
            } else {
                const Type* hint = tag_ty ? tag_ty : res.types.bool_t();
                for (const auto& ce : sc->exprs) {
                    const Type* ce_ty = check_expr(ce.get(), res, hint);
                    if (!ce_ty) continue;
                    if (tag_ty == nullptr) {
                        if (!ce_ty->is_bool()) {
                            diag_.report_error(ce->span,
                                               std::format("case expression in tagless switch must be bool, got '{}'",
                                                           ce_ty->name));
                        }
                    } else if (tag_ty->is_slice() || tag_ty->is_map() || tag_ty->is_func()) {
                        if (!is_nil_lit(ce.get())) {
                            diag_.report_error(ce->span,
                                               std::format("type '{}' can only be compared to nil", tag_ty->name));
                        } else {
                            res.expr_types[ce.get()] = tag_ty;
                        }
                    } else if (!is_assignable(tag_ty, ce.get(), res)) {
                        diag_.report_error(ce->span,
                                           std::format("case expression of type '{}' is incompatible with switch tag '{}'",
                                                       ce_ty->name, tag_ty->name));
                    }
                }
            }
            if (type_switch_ != nullptr && sc->binds && !sc->body.empty()) {
                pending_type_switch_bindings_.try_emplace(sc->body.front().get(), nullptr);
            }
            push_scope();
            ++func_frames_.back().switch_depth;
            for (const auto& bs : sc->body) {
                check_stmt(*bs, res);
            }
            --func_frames_.back().switch_depth;
            pop_scope();
            out.cases.push_back(sc);
        } else if (const auto* cif_ptr = std::get_if<std::unique_ptr<ComptimeSwitchIf>>(&clause)) {
            const ComptimeSwitchIf& cif = **cif_ptr;
            auto cond_cv = eval_const_expr(cif.cond.get(), res.types.bool_t(), res, true);
            bool taken = false;
            if (cond_cv) {
                if (!cond_cv->type || !cond_cv->type->is_bool()) {
                    diag_.report_error(cif.cond->span,
                                       std::format("comptime if condition must be 'bool', got '{}'",
                                                   cond_cv->type ? cond_cv->type->name : "<err>"));
                } else {
                    taken = cond_cv->bool_val;
                }
            }
            if (taken) {
                expand_switch_clauses(cif.then_clauses, tag_ty, seen_default, out, res);
            } else {
                expand_switch_clauses(cif.else_clauses, tag_ty, seen_default, out, res);
            }
        } else {
            const ComptimeSwitchFor& cfor = *std::get<std::unique_ptr<ComptimeSwitchFor>>(clause);
            const Type* target_ty = resolve_type_expr(cfor.target_type.get(), res);
            if (target_ty == nullptr) {
                continue;
            }
            if (cfor.is_variants) {
                if (!target_ty->is_enum()) {
                    diag_.report_error(cfor.target_type->span,
                                       std::format("variants_of<T>() requires an enum type, got '{}'", target_ty->name));
                    continue;
                }
                const EnumInfo* einfo = target_ty->enum_info;
                for (size_t i = 0; i < einfo->variants.size(); ++i) {
                    auto cloned = std::make_unique<std::vector<SwitchClauseVariant>>();
                    cloned->reserve(cfor.body_clauses.size());
                    for (const auto& sub : cfor.body_clauses) {
                        cloned->push_back(clone_switch_clause(sub));
                    }
                    out.owned_clause_lists.push_back(std::move(cloned));
                    const auto& persistent_clauses = *out.owned_clause_lists.back();
                    comptime_field_scopes_.push_back({{cfor.field_var, ComptimeFieldBinding{target_ty, i, true}}});
                    expand_switch_clauses(persistent_clauses, tag_ty, seen_default, out, res);
                    comptime_field_scopes_.pop_back();
                }
                continue;
            }
            if (!target_ty->is_user_struct()) {
                diag_.report_error(cfor.target_type->span,
                                   std::format("fields_of<T>() requires a struct type, got '{}'", target_ty->name));
                continue;
            }
            const StructInfo* sinfo = target_ty->struct_info;
            for (size_t i = 0; i < sinfo->fields.size(); ++i) {
                auto cloned = std::make_unique<std::vector<SwitchClauseVariant>>();
                cloned->reserve(cfor.body_clauses.size());
                for (const auto& sub : cfor.body_clauses) {
                    cloned->push_back(clone_switch_clause(sub));
                }
                out.owned_clause_lists.push_back(std::move(cloned));
                const auto& persistent_clauses = *out.owned_clause_lists.back();
                comptime_field_scopes_.push_back({{cfor.field_var, ComptimeFieldBinding{target_ty, i, false}}});
                expand_switch_clauses(persistent_clauses, tag_ty, seen_default, out, res);
                comptime_field_scopes_.pop_back();
            }
        }
    }
}

void TypeChecker::check_switch_stmt(const SwitchStmt& sw, const Stmt& stmt, SemaResult& res) {
    push_scope();
    if (sw.init) {
        check_stmt(*sw.init, res);
    }
    const Type* tag_ty = nullptr;
    if (sw.tag) {
        tag_ty = check_expr(sw.tag.get(), res);
        if (sw.is_type_switch) {
            if (tag_ty && !tag_ty->is_interface() && !tag_ty->is_any()) {
                diag_.report_error(sw.tag->span,
                                   std::format("'switch type' requires an interface or 'any' value, not '{}'",
                                               tag_ty->name));
                tag_ty = nullptr;
            }
        } else if (tag_ty && (tag_ty->is_void() || tag_ty->is_tuple() || tag_ty->is_user_struct() ||
                              (tag_ty->is_array() && !tag_ty->is_comparable()))) {
            diag_.report_error(sw.tag->span,
                               std::format("cannot switch on value of type '{}'", tag_ty->name));
        }
    }
    if (sw.is_type_switch && tag_ty == nullptr) {
        // Check the case bodies against any, so one bad value does not hide their errors.
        tag_ty = res.types.any_t();
    }
    res.stmt_types[&stmt] = tag_ty ? tag_ty : res.types.bool_t();

    TypeSwitchState state{};
    state.tag = tag_ty;
    TypeSwitchState* saved_state = std::exchange(type_switch_, sw.is_type_switch ? &state : nullptr);
    bool seen_default = false;
    auto& resolved = res.resolved_switch_cases[&stmt];
    resolved.owned_clause_lists.clear();
    resolved.cases.clear();
    expand_switch_clauses(sw.clauses, tag_ty, seen_default, resolved, res);
    type_switch_ = saved_state;
    if (sw.is_type_switch && state.has_bind_span && !state.bind_used && !in_generic_instance() &&
        state.bind_name != "_" && state.bind_name.find(' ') == std::string::npos) {
        diag_.report_warning(state.bind_span, std::format("unused variable '{}'", state.bind_name));
    }
    if (!sw.is_type_switch && tag_ty != nullptr && tag_ty->is_enum()) {
        check_enum_switch(sw, stmt, tag_ty, seen_default, res);
    }
    pop_scope();
}

void TypeChecker::check_type_switch_case(const SwitchCase& sc, SemaResult& res) {
    TypeSwitchState& state = *type_switch_;
    if (sc.has_nil) {
        if (state.seen_nil) {
            diag_.report_error(sc.span, "duplicate case 'nil' in 'switch type'");
        }
        state.seen_nil = true;
    }
    // Generic code may list types that coincide or never match once instantiated.
    const bool generic = in_generic_instance();
    auto& listed = res.type_switch_cases[&sc];
    listed.clear();
    for (const auto& te : sc.types) {
        const Type* ty = resolve_type_expr(te.get(), res);
        if (ty == nullptr) {
            continue;
        }
        if (ty->is_void() || ty->is_tuple() || ty->is_any() || ty->is_nil()) {
            diag_.report_error(te->span, std::format("'{}' cannot be a 'switch type' case", ty->name));
            continue;
        }
        listed.push_back(ty);
        if (generic) {
            continue;
        }
        if (std::string reason; !dynamic_type_possible(ty, state.tag, res, &reason)) {
            diag_.report_error(te->span, std::format("case '{}' can never match: {}", ty->name, reason));
            continue;
        }
        if (std::ranges::find(state.seen, ty) != state.seen.end()) {
            diag_.report_error(te->span, std::format("duplicate case '{}' in 'switch type'", ty->name));
            continue;
        }
        if (!ty->is_interface()) {
            for (const Type* earlier : state.seen) {
                if (earlier->is_interface() && satisfies_interface(ty, earlier, res)) {
                    diag_.report_error(te->span,
                                       std::format("case '{}' can never match: the earlier case '{}' matches it",
                                                   ty->name, earlier->name));
                    break;
                }
            }
        }
        state.seen.push_back(ty);
    }
    if (sc.binds && sc.types.size() == 1 && !sc.has_nil && listed.size() == 1) {
        pending_type_switch_bindings_[sc.body.front().get()] = listed.front();
    }
}

void TypeChecker::check_delayed_call(const Expr& expr, std::string_view keyword, SemaResult& res) {
    const auto* call = std::get_if<CallExpr>(&expr.node);
    if (call == nullptr) {
        diag_.report_error(expr.span, std::format("{} expression must be a function or method call", keyword));
        return;
    }
    if (!check_expr(&expr, res)) {
        return;
    }
    auto it = res.calls.find(call);
    if (it == res.calls.end()) {
        diag_.report_error(expr.span, std::format("{} requires a runtime call", keyword));
        return;
    }
    switch (it->second.kind) {
    case ResolvedCall::Kind::BuiltinLen:
    case ResolvedCall::Kind::BuiltinCap:
    case ResolvedCall::Kind::BuiltinAppend:
    case ResolvedCall::Kind::BuiltinGrow:
    case ResolvedCall::Kind::BuiltinShrink:
    case ResolvedCall::Kind::BuiltinCopy:
    case ResolvedCall::Kind::BuiltinUnbox:
    case ResolvedCall::Kind::Conversion:
        diag_.report_error(expr.span, std::format("{} cannot be used on this builtin/conversion call", keyword));
        break;
    default:
        break;
    }
}

} // namespace baf_lang
