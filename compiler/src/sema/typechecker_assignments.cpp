#include "sema/typechecker_internal.hpp"

#include <algorithm>
#include <format>

namespace baf_lang {

using sema_detail::is_nil_lit;
using sema_detail::is_nilable_type;
using sema_detail::is_untyped_float_lit;
using sema_detail::is_untyped_int_lit;

bool TypeChecker::is_comptime_item_field(const FieldExpr& field, const SemaResult& res) const noexcept {
    // What a pointer in the item points to is not part of it.
    const auto through_pointer = [&](const FieldExpr& access) {
        const auto it = res.fields.find(&access);
        return it != res.fields.end() && it->second.auto_deref;
    };
    if (through_pointer(field)) return false;
    const Expr* base = field.base.get();
    while (const auto* inner = std::get_if<FieldExpr>(&base->node)) {
        if (through_pointer(*inner)) return false;
        base = inner->base.get();
    }
    const auto* id = std::get_if<IdentExpr>(&base->node);
    if (id == nullptr) return false;
    const auto entry = lookup_var(id->name);
    return entry && entry->is_comptime_item;
}

bool TypeChecker::is_lvalue(const Expr* expr, const SemaResult& res) const noexcept {
    if (expr == nullptr) return false;
    if (const auto* id = std::get_if<IdentExpr>(&expr->node)) {
        if (id->name == "_") return true;
        if (auto entry = lookup_var(id->name)) {
            return !entry->is_const;
        }
        return false;
    }
    if (const auto* fe = std::get_if<FieldExpr>(&expr->node)) {
        if (auto qit = res.qualified_globals.find(fe); qit != res.qualified_globals.end()) {
            return !qit->second.is_const;
        }
        return !is_comptime_item_field(*fe, res);
    }
    if (const auto* idx = std::get_if<IndexExpr>(&expr->node)) {
        auto bit = res.expr_types.find(idx->base.get());
        if (bit != res.expr_types.end() && bit->second != nullptr) {
            if (bit->second->is_array()) return is_lvalue(idx->base.get(), res);
            return bit->second->is_slice() || bit->second->is_map();
        }
        return false;
    }
    if (const auto* un = std::get_if<UnaryExpr>(&expr->node)) {
        return un->op == TokenKind::Star;
    }
    return false;
}

bool TypeChecker::is_addressable(const Expr* expr, const SemaResult& res) const noexcept {
    if (expr == nullptr) return false;
    if (const auto* id = std::get_if<IdentExpr>(&expr->node)) {
        if (id->name == "_") return false;
        if (auto entry = lookup_var(id->name)) {
            return !entry->is_const;
        }
        return false;
    }
    if (const auto* fe = std::get_if<FieldExpr>(&expr->node)) {
        if (auto qit = res.qualified_globals.find(fe); qit != res.qualified_globals.end()) {
            return !qit->second.is_const;
        }
        return !is_comptime_item_field(*fe, res);
    }
    if (const auto* idx = std::get_if<IndexExpr>(&expr->node)) {
        auto bit = res.expr_types.find(idx->base.get());
        if (bit != res.expr_types.end() && bit->second != nullptr && bit->second->is_array()) {
            return is_addressable(idx->base.get(), res);
        }
        return bit != res.expr_types.end() && bit->second != nullptr && bit->second->is_slice();
    }
    if (const auto* un = std::get_if<UnaryExpr>(&expr->node)) {
        return un->op == TokenKind::Star;
    }
    return false;
}

void TypeChecker::note_address_taken(const Expr* expr, SemaResult& res) {
    // Code holding a *T assumes natural alignment, which packed fields lack.
    const Expr* target = expr;
    const auto target_type = res.expr_types.find(target);
    const bool may_misalign = target_type != res.expr_types.end() &&
                              !sema_detail::is_byte_aligned(target_type->second);
    while (expr != nullptr) {
        if (std::holds_alternative<IdentExpr>(expr->node)) {
            // Runtime-mode functions keep their locals on the stack, whoever holds an address.
            const bool on_stack = current_func_ != nullptr && current_func_->is_runtime;
            if (auto it = res.expr_var_decls.find(expr);
                !on_stack && it != res.expr_var_decls.end() && it->second != nullptr) {
                res.escaped_vars.insert(it->second);
            }
            return;
        }
        if (const auto* fe = std::get_if<FieldExpr>(&expr->node)) {
            auto rit = res.fields.find(fe);
            if (rit != res.fields.end() && may_misalign && rit->second.struct_type->struct_info->is_packed) {
                diag_.report_error(target->span,
                                   std::format("cannot take address of field '{}' in packed struct '{}'",
                                               fe->field, rit->second.struct_type->name));
                return;
            }
            if (rit != res.fields.end() && rit->second.auto_deref) {
                // Base is already a pointer; taking &base.field does not escape base's local pointer slot.
                return;
            }
            expr = fe->base.get();
            continue;
        }
        if (const auto* idx = std::get_if<IndexExpr>(&expr->node)) {
            // An element of an array lives in the array; one of a slice is already on the heap.
            auto bit = res.expr_types.find(idx->base.get());
            if (bit == res.expr_types.end() || bit->second == nullptr || !bit->second->is_array()) return;
            expr = idx->base.get();
            continue;
        }
        return;
    }
}

bool TypeChecker::satisfies_interface(const Type* concrete, const Type* iface, const SemaResult& res,
                                        std::string* reason) const {
    return type_satisfies_interface(concrete, iface, res, current_pkg_id_, reason);
}

bool TypeChecker::in_generic_instance() const noexcept {
    return std::ranges::any_of(type_param_scopes_, [](const auto& scope) { return !scope.empty(); });
}

bool TypeChecker::dynamic_type_possible(const Type* target, const Type* source, const SemaResult& res,
                                        std::string* reason) const {
    // Any type might implement another interface as well, and an instance of
    // generic code may test types that the source can never hold.
    if (source->is_any() || target->is_interface() || in_generic_instance()) {
        return true;
    }
    return satisfies_interface(target, source, res, reason);
}

bool type_satisfies_interface(const Type* concrete, const Type* iface, const SemaResult& res,
                              size_t from_pkg_id, std::string* reason) {
    if (concrete == nullptr || iface == nullptr || !iface->is_interface()) {
        return false;
    }
    if (concrete == iface) {
        return true;
    }
    const InterfaceInfo* target_info = iface->interface_info;
    if (concrete->is_interface()) {
        const InterfaceInfo* src_info = concrete->interface_info;
        for (const auto& im : target_info->methods) {
            auto mit = src_info->method_map.find(im.name);
            if (mit == src_info->method_map.end()) {
                if (reason) {
                    *reason = std::format("type '{}' does not implement method '{}' of '{}'",
                                          concrete->name, im.name, iface->name);
                }
                return false;
            }
            const InterfaceMethodSig& cm = src_info->methods[mit->second];
            if (cm.params != im.params || cm.return_type != im.return_type || cm.is_variadic != im.is_variadic) {
                if (reason) {
                    *reason = std::format("method '{}' on '{}' has incompatible signature for '{}'",
                                          im.name, concrete->name, iface->name);
                }
                return false;
            }
        }
        return true;
    }

    const bool is_ptr = concrete->is_pointer();
    const Type* base = is_ptr ? concrete->elem : concrete;
    if (base == nullptr || !base->can_have_methods()) {
        if (reason) {
            *reason = std::format("type '{}' does not implement interface '{}'", concrete->name, iface->name);
        }
        return false;
    }

    const auto& methods = base->type_methods();
    const size_t owner_pkg_id = base->type_owner_pkg_id();
    for (const auto& im : target_info->methods) {
        auto mit = methods.find(im.name);
        if (mit == methods.end()) {
            if (reason) {
                *reason = std::format("type '{}' does not implement method '{}' of '{}'",
                                      concrete->name, im.name, iface->name);
            }
            return false;
        }
        const FuncSig& msig = res.func_sigs.at(mit->second);
        if (from_pkg_id != any_package_id && owner_pkg_id != from_pkg_id && !msig.is_public) {
            if (reason) {
                *reason = std::format("method '{}' on '{}' is private and cannot satisfy '{}'",
                                      im.name, concrete->name, iface->name);
            }
            return false;
        }
        if (!is_ptr && msig.receiver_type != nullptr && msig.receiver_type->is_pointer()) {
            if (reason) {
                *reason = std::format("method '{}' on '{}' requires pointer receiver to satisfy '{}'",
                                      im.name, concrete->name, iface->name);
            }
            return false;
        }
        if (msig.params != im.params || msig.return_type != im.return_type ||
            msig.is_variadic != im.is_variadic) {
            if (reason) {
                *reason = std::format("method '{}' on '{}' has incompatible signature for '{}'",
                                      im.name, concrete->name, iface->name);
            }
            return false;
        }
    }
    return true;
}

bool TypeChecker::is_assignable(const Type* target, const Expr* rhs, SemaResult& res) {
    if (target == nullptr || rhs == nullptr) return false;
    auto it = res.expr_types.find(rhs);
    if (it == res.expr_types.end() || it->second == nullptr) return false;
    const Type* rty = it->second;

    if (target == rty) return true;
    if (is_nilable_type(target) && is_nil_lit(rhs)) {
        res.expr_types[rhs] = target;
        return true;
    }
    if (target->is_plain_numeric() && is_untyped_int_lit(rhs)) {
        res.expr_types[rhs] = target;
        return true;
    }
    if (target->is_float() && is_untyped_float_lit(rhs)) {
        res.expr_types[rhs] = target;
        return true;
    }
    if ((target->is_any() && !rty->is_void() && !rty->is_tuple()) ||
        (target->is_interface() && !rty->is_nil() && satisfies_interface(rty, target, res))) {
        res.iface_coercions[rhs] = target;
        return true;
    }
    return false;
}

void TypeChecker::coerce_tuple_element_to_any(const Expr* tuple, size_t index, SemaResult& res) {
    auto [entry, inserted] = res.any_tuple_coercions.try_emplace(tuple, res.expr_types.at(tuple));
    auto elements = entry->second->tuple_elems;
    elements[index] = res.types.any_t();
    entry->second = res.types.tuple_of(std::move(elements));
}

void TypeChecker::check_multi_assign(const MultiAssignStmt& ma, const Stmt& stmt, SemaResult& res) {
    std::vector<const Type*> lhs_types(ma.targets.size(), nullptr);
    if (ma.is_short_decl) {
        for (size_t i = 0; i < ma.targets.size(); ++i) {
            const auto& id = std::get<IdentExpr>(ma.targets[i]->node);
            if (auto it = scopes_.back().find(id.name); it != scopes_.back().end()) {
                lhs_types[i] = it->second.type;
            }
        }
    } else {
        for (size_t i = 0; i < ma.targets.size(); ++i) {
            if (const auto* id = std::get_if<IdentExpr>(&ma.targets[i]->node); id && id->name == "_") {
                continue;
            }
            const Expr* saved_suppress = suppress_use_ident_;
            if (std::holds_alternative<IdentExpr>(ma.targets[i]->node)) {
                suppress_use_ident_ = ma.targets[i].get();
            }
            lhs_types[i] = check_expr(ma.targets[i].get(), res);
            suppress_use_ident_ = saved_suppress;
            if (lhs_types[i] && !is_lvalue(ma.targets[i].get(), res)) {
                diag_.report_error(ma.targets[i]->span, "expression is not assignable");
            }
        }
    }

    std::vector<const Type*> rhs_types;
    if (ma.values.size() == 1) {
        const Type* hint = ma.targets.size() == 1 ? lhs_types[0] : nullptr;
        const Type* rty = check_expr(ma.values[0].get(), res, hint);
        if (!rty) return;
        if (rty->is_tuple()) {
            if (rty->tuple_elems.size() != ma.targets.size()) {
                diag_.report_error(stmt.span,
                                   std::format("assignment count mismatch: {} = {}",
                                               ma.targets.size(), rty->tuple_elems.size()));
                return;
            }
            rhs_types = rty->tuple_elems;
        } else {
            if (ma.targets.size() != 1) {
                diag_.report_error(stmt.span,
                                   std::format("assignment count mismatch: {} = 1", ma.targets.size()));
                return;
            }
            rhs_types.push_back(rty);
        }
    } else {
        if (ma.values.size() != ma.targets.size()) {
            diag_.report_error(stmt.span,
                               std::format("assignment count mismatch: {} = {}",
                                           ma.targets.size(), ma.values.size()));
            return;
        }
        rhs_types.reserve(ma.values.size());
        for (size_t i = 0; i < ma.values.size(); ++i) {
            const Type* rty = check_expr(ma.values[i].get(), res, lhs_types[i]);
            if (!rty) return;
            if (rty->is_tuple()) {
                diag_.report_error(ma.values[i]->span, "multiple-value expression not allowed in multi-value list");
                return;
            }
            rhs_types.push_back(rty);
        }
    }

    res.multi_stmt_types[&stmt] = rhs_types;

    if (ma.is_short_decl) {
        bool has_new_var = false;
        for (size_t i = 0; i < ma.targets.size(); ++i) {
            const auto& id = std::get<IdentExpr>(ma.targets[i]->node);
            const Type* rty = rhs_types[i];
            if (rty->is_void()) {
                diag_.report_error(stmt.span, "cannot assign void value to variable");
                continue;
            }
            if (rty->is_nil()) {
                diag_.report_error(stmt.span, "cannot infer type from 'nil' in ':='");
                continue;
            }
            if (id.name == "_") {
                continue;
            }
            if (auto it = scopes_.back().find(id.name); it != scopes_.back().end()) {
                bool ok_redecl = (it->second.type == rty);
                if (!ok_redecl) {
                    if (ma.values.size() == ma.targets.size()) {
                        ok_redecl = is_assignable(it->second.type, ma.values[i].get(), res);
                    } else if (it->second.type->is_any()) {
                        coerce_tuple_element_to_any(ma.values[0].get(), i, res);
                        ok_redecl = true;
                    } else if (it->second.type->is_interface() && satisfies_interface(rty, it->second.type, res)) {
                        ok_redecl = true;
                    }
                }
                if (it->second.is_const) {
                    diag_.report_error(ma.targets[i]->span,
                                       std::format("cannot assign to constant '{}'", id.name));
                } else if (!ok_redecl) {
                    diag_.report_error(ma.targets[i]->span,
                                       std::format("cannot assign '{}' to '{}' of type '{}' in ':='",
                                                   rty->name, id.name, it->second.type->name));
                } else {
                    res.multi_redecl_targets.insert(ma.targets[i].get());
                    res.expr_var_decls[ma.targets[i].get()] = it->second.decl_node;
                    res.expr_types[ma.targets[i].get()] = it->second.type;
                    record_editor_hover(res, ma.targets[i]->span, it->second.type, id.name);
                }
            } else {
                has_new_var = true;
                declare_local(id.name, rty, false, ma.targets[i].get(), ma.targets[i]->span,
                              res, ma.targets[i]->span);
                res.expr_var_decls[ma.targets[i].get()] = ma.targets[i].get();
                res.expr_types[ma.targets[i].get()] = rty;
            }
        }
        if (!has_new_var && !diag_.has_errors()) {
            diag_.report_error(stmt.span, "no new variables on left side of ':='");
        }
    } else {
        for (size_t i = 0; i < ma.targets.size(); ++i) {
            if (const auto* id = std::get_if<IdentExpr>(&ma.targets[i]->node); id && id->name == "_") {
                if (rhs_types[i]->is_void()) {
                    diag_.report_error(stmt.span, "cannot assign void value to '_'");
                }
                continue;
            }
            if (!lhs_types[i]) continue;
            if (ma.values.size() == ma.targets.size()) {
                if (!is_assignable(lhs_types[i], ma.values[i].get(), res)) {
                    diag_.report_error(ma.targets[i]->span,
                                       std::format("cannot assign '{}' to '{}'",
                                                   rhs_types[i]->name, lhs_types[i]->name));
                }
            } else if (lhs_types[i] != rhs_types[i]) {
                if (lhs_types[i]->is_any()) {
                    coerce_tuple_element_to_any(ma.values[0].get(), i, res);
                } else if (!lhs_types[i]->is_interface() || !satisfies_interface(rhs_types[i], lhs_types[i], res)) {
                    diag_.report_error(ma.targets[i]->span,
                                       std::format("cannot assign '{}' to '{}'",
                                                   rhs_types[i]->name, lhs_types[i]->name));
                }
            }
        }
    }
}

} // namespace baf_lang
