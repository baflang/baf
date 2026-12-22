#include "sema/typechecker_internal.hpp"

#include <format>
#include <utility>

namespace baf_lang {

using sema_detail::classify_intrinsic;
using sema_detail::direct_call_kind;
using sema_detail::method_cache_args;

namespace {

// Restores the arguments a call was written with, after an earlier check packed them.
void unpack_variadic_args(const CallExpr& call) {
    if (!call.packed) {
        return;
    }
    std::unique_ptr<Expr> pack = std::move(call.args.back());
    call.args.pop_back();
    if (auto* lit = std::get_if<SliceLitExpr>(&pack->node)) {
        for (auto& el : lit->elems) {
            call.args.push_back(std::move(el));
        }
    }
    call.packed = false;
}

} // namespace

const Type* TypeChecker::check_call(const CallExpr& call, const Expr* call_expr, SemaResult& res) {
    unpack_variadic_args(call);
    const Type* type = check_call_target(call, call_expr, res);
    if (call.spread && !spread_checked_.contains(&call)) {
        diag_.report_error(call.args.back()->span, "'...' can only pass a slice to a variadic parameter");
    }
    return type;
}

bool TypeChecker::check_generic_arg_count(const FuncDecl& tmpl, const CallExpr& call, const Expr* call_expr,
                                          std::string_view target_name) {
    const bool variadic = !tmpl.params.empty() && tmpl.params.back().is_variadic;
    if (variadic && !call.spread) {
        if (call.args.size() + 1 >= tmpl.params.size()) {
            return true;
        }
        diag_.report_error(call_expr->span, std::format("{} expects at least {} arguments, got {}", target_name,
                                                        tmpl.params.size() - 1, call.args.size()));
        return false;
    }
    if (call.args.size() == tmpl.params.size()) {
        return true;
    }
    diag_.report_error(call_expr->span, std::format("{} expects {} arguments, got {}", target_name,
                                                    tmpl.params.size(), call.args.size()));
    return false;
}

bool TypeChecker::check_variadic_call_args(const std::vector<const Type*>& param_types, const CallExpr& call,
                                           const Expr* call_expr, std::string_view target_name, SemaResult& res,
                                           const std::vector<bool>* already_checked) {
    const size_t fixed = param_types.size() - 1;
    const Type* slice_ty = param_types.back();
    const auto checked = [&](size_t i) {
        return already_checked != nullptr && i < already_checked->size() && (*already_checked)[i];
    };
    // index counts the arguments as written, from 0.
    const auto check_arg = [&](const Expr* arg, const Type* want, size_t index) {
        const Type* aty = checked(index) ? res.expr_types[arg] : check_expr(arg, res, want);
        if (aty && aty->is_tuple()) {
            diag_.report_error(arg->span, "multiple-value expression cannot be used as single argument");
        } else if (aty && want && !is_assignable(want, arg, res)) {
            diag_.report_error(arg->span, std::format("argument {} to {} has type '{}', expected '{}'",
                                                      index + 1, target_name, aty->name, want->name));
        }
    };

    if (call.spread) {
        spread_checked_.insert(&call);
        if (call.args.size() > param_types.size()) {
            diag_.report_error(call.args[fixed]->span,
                               std::format("cannot pass other variadic arguments with '...' in call to {}",
                                           target_name));
            return false;
        }
        if (call.args.size() < param_types.size()) {
            diag_.report_error(call_expr->span, std::format("{} expects {} arguments, got {}", target_name,
                                                            param_types.size(), call.args.size()));
            return false;
        }
        for (size_t i = 0; i < call.args.size(); ++i) {
            check_arg(call.args[i].get(), param_types[i], i);
        }
        return true;
    }
    if (call.args.size() < fixed) {
        diag_.report_error(call_expr->span, std::format("{} expects at least {} arguments, got {}", target_name,
                                                        fixed, call.args.size()));
        return false;
    }
    for (size_t i = 0; i < fixed; ++i) {
        check_arg(call.args[i].get(), param_types[i], i);
    }
    const Type* elem_ty = slice_ty ? slice_ty->elem : nullptr;
    for (size_t i = fixed; i < call.args.size(); ++i) {
        check_arg(call.args[i].get(), elem_ty, i);
    }

    // Pack the variadic arguments into one slice, or pass nil when there are none.
    std::vector<std::unique_ptr<Expr>> rest;
    for (size_t i = fixed; i < call.args.size(); ++i) {
        rest.push_back(std::move(call.args[i]));
    }
    call.args.resize(fixed);
    std::unique_ptr<Expr> pack;
    if (rest.empty()) {
        const SourceLoc end = call_expr->span.end;
        pack = std::make_unique<Expr>(Expr{SourceSpan{end, end}, NilExpr{}});
    } else {
        const SourceSpan span{rest.front()->span.start, rest.back()->span.end};
        pack = std::make_unique<Expr>(Expr{span, SliceLitExpr{nullptr, std::move(rest)}});
    }
    res.expr_types[pack.get()] = slice_ty;
    call.args.push_back(std::move(pack));
    call.packed = true;
    return true;
}

bool TypeChecker::check_call_args(const std::vector<const Type*>& param_types, bool variadic, const CallExpr& call,
                                  const Expr* call_expr, std::string_view target_name, SemaResult& res,
                                  const std::vector<bool>* already_checked) {
    if (variadic && !param_types.empty()) {
        return check_variadic_call_args(param_types, call, call_expr, target_name, res, already_checked);
    }
    if (call.spread) {
        spread_checked_.insert(&call);
        diag_.report_error(call.args.back()->span,
                           std::format("cannot use '...' in call to {}, which is not variadic", target_name));
    }
    if (call.args.size() == 1 && param_types.size() > 1) {
        const Type* aty = (already_checked && !already_checked->empty() && (*already_checked)[0])
                              ? res.expr_types[call.args[0].get()]
                              : check_expr(call.args[0].get(), res);
        if (aty && aty->is_tuple()) {
            if (aty->tuple_elems.size() != param_types.size()) {
                diag_.report_error(call_expr->span,
                                   std::format("{} expects {} arguments, got {}",
                                               target_name, param_types.size(), aty->tuple_elems.size()));
                return false;
            }
            for (size_t i = 0; i < param_types.size(); ++i) {
                if (param_types[i]->is_any() && aty->tuple_elems[i] != param_types[i]) {
                    coerce_tuple_element_to_any(call.args[0].get(), i, res);
                    continue;
                }
                if (aty->tuple_elems[i] != param_types[i] &&
                    !(param_types[i]->is_interface() &&
                      satisfies_interface(aty->tuple_elems[i], param_types[i], res))) {
                    diag_.report_error(call.args[0]->span,
                                       std::format("argument {} to {} has type '{}', expected '{}'",
                                                   i + 1, target_name, aty->tuple_elems[i]->name, param_types[i]->name));
                }
            }
            return true;
        }
    }
    if (call.args.size() != param_types.size()) {
        diag_.report_error(call_expr->span,
                           std::format("{} expects {} arguments, got {}",
                                       target_name, param_types.size(), call.args.size()));
        return false;
    }
    for (size_t i = 0; i < call.args.size(); ++i) {
        const Type* aty = (already_checked && i < already_checked->size() && (*already_checked)[i])
                              ? res.expr_types[call.args[i].get()]
                              : check_expr(call.args[i].get(), res, param_types[i]);
        if (aty && aty->is_tuple()) {
            diag_.report_error(call.args[i]->span, "multiple-value expression cannot be used as single argument");
            continue;
        }
        if (aty && param_types[i] && !is_assignable(param_types[i], call.args[i].get(), res)) {
            diag_.report_error(call.args[i]->span,
                               std::format("argument {} to {} has type '{}', expected '{}'",
                                           i + 1, target_name, aty->name, param_types[i]->name));
        }
    }
    return true;
}

const Type* TypeChecker::check_call_target(const CallExpr& call, const Expr* call_expr, SemaResult& res) {
    if (auto cty = try_check_comptime_call(call, call_expr, res)) {
        return *cty;
    }
    if (const auto* gi = std::get_if<GenericInstExpr>(&call.callee->node)) {
        const auto* id = std::get_if<IdentExpr>(&gi->target->node);
        if (id && id->name == "unbox") {
            if (gi->type_args.size() != 1 || call.args.size() != 1) {
                diag_.report_error(call_expr->span, "'unbox<T>' expects one type and one value argument");
                return nullptr;
            }
            const Type* target = resolve_type_expr(gi->type_args[0].get(), res);
            const Type* source = check_expr(call.args[0].get(), res);
            if (!target || !source) return nullptr;
            if (target->is_void() || target->is_tuple() || target->is_any()) {
                diag_.report_error(gi->type_args[0]->span, "'unbox<T>' requires a storable type other than 'any'");
                return nullptr;
            }
            if (!source->is_any() && !source->is_interface()) {
                diag_.report_error(call.args[0]->span,
                                   std::format("'unbox<T>' requires an interface or 'any' value, not '{}'",
                                               source->name));
                return nullptr;
            }
            if (std::string reason; !dynamic_type_possible(target, source, res, &reason)) {
                diag_.report_error(gi->type_args[0]->span,
                                   std::format("'unbox<{}>' can never succeed: {}", target->name, reason));
                return nullptr;
            }
            res.calls[&call] = ResolvedCall{ResolvedCall::Kind::BuiltinUnbox, nullptr, false, false, target};
            return res.types.tuple_of({target, res.types.bool_t()});
        }
        if (id && id->name == "enum_from") {
            if (gi->type_args.size() != 1 || call.args.size() != 1 || call.spread) {
                diag_.report_error(call_expr->span, "'enum_from<T>' expects one type and one integer argument");
                return nullptr;
            }
            const Type* target = resolve_type_expr(gi->type_args[0].get(), res);
            if (!target) return nullptr;
            if (!target->is_enum()) {
                diag_.report_error(gi->type_args[0]->span,
                                   std::format("'enum_from<T>' requires an enum type, got '{}'", target->name));
                return nullptr;
            }
            if (target->is_payload_enum()) {
                diag_.report_error(gi->type_args[0]->span,
                                   std::format("'enum_from<T>' cannot convert to enum '{}', whose variants carry payloads",
                                               target->name));
                return nullptr;
            }
            const Type* src_ty = check_expr(call.args[0].get(), res, target->enum_info->backing);
            if (!src_ty) return nullptr;
            if (!src_ty->is_plain_integer()) {
                diag_.report_error(call.args[0]->span,
                                   std::format("'enum_from<{}>' requires an integer argument, got '{}'",
                                               target->name, src_ty->name));
                return nullptr;
            }
            res.calls[&call] = ResolvedCall{ResolvedCall::Kind::BuiltinEnumFrom, nullptr, false, false, target};
            return res.types.tuple_of({target, res.types.bool_t()});
        }
        if (auto enum_opt = try_resolve_enum_generic_inst(*gi, res)) {
            if (*enum_opt == nullptr) return nullptr;
            return check_enum_conversion(call, call_expr, *enum_opt, res);
        }
    }
    if (const auto* id = std::get_if<IdentExpr>(&call.callee->node)) {
        if (id->name == "len") {
            if (call.args.size() != 1) {
                diag_.report_error(call_expr->span, "builtin 'len' expects exactly 1 argument");
                return nullptr;
            }
            const Type* arg_ty = check_expr(call.args[0].get(), res);
            if (!arg_ty) return nullptr;
            if (!arg_ty->is_string() && !arg_ty->is_slice() && !arg_ty->is_map() && !arg_ty->is_array()) {
                diag_.report_error(call.args[0]->span,
                                   std::format("'len' requires str, slice, array, or map, got '{}'", arg_ty->name));
                return nullptr;
            }
            res.calls[&call] = ResolvedCall{ResolvedCall::Kind::BuiltinLen, nullptr, false, false, nullptr};
            return res.types.i64_t();
        }

        if (id->name == "cap") {
            if (call.args.size() != 1) {
                diag_.report_error(call_expr->span, "builtin 'cap' expects exactly 1 argument");
                return nullptr;
            }
            const Type* arg_ty = check_expr(call.args[0].get(), res);
            if (!arg_ty) return nullptr;
            if (!arg_ty->is_slice()) {
                diag_.report_error(call.args[0]->span,
                                   std::format("'cap' requires slice, got '{}'", arg_ty->name));
                return nullptr;
            }
            res.calls[&call] = ResolvedCall{ResolvedCall::Kind::BuiltinCap, nullptr, false, false, nullptr};
            return res.types.i64_t();
        }

        if (id->name == "append") {
            if (call.args.size() < 2) {
                diag_.report_error(call_expr->span, "builtin 'append' expects slice and at least 1 element");
                return nullptr;
            }
            const Type* slice_ty = check_expr(call.args[0].get(), res);
            if (!slice_ty) return nullptr;
            if (!slice_ty->is_slice()) {
                diag_.report_error(call.args[0]->span,
                                   std::format("first argument to 'append' must be a slice, got '{}'", slice_ty->name));
                return nullptr;
            }
            if (call.spread) {
                spread_checked_.insert(&call);
                if (call.args.size() > 2) {
                    diag_.report_error(call.args[2]->span,
                                       "cannot pass other elements with '...' in call to 'append'");
                    return nullptr;
                }
                // Like copy, append takes the bytes of a str into a []u8.
                const Type* src_ty = check_expr(call.args[1].get(), res, slice_ty);
                if (src_ty && src_ty != slice_ty && !(slice_ty->elem == res.types.u8_t() && src_ty->is_string())) {
                    diag_.report_error(call.args[1]->span,
                                       std::format("cannot append '{}' to '{}'", src_ty->name, slice_ty->name));
                }
                res.calls[&call] = ResolvedCall{ResolvedCall::Kind::BuiltinAppend, nullptr, false, false, nullptr};
                return slice_ty;
            }
            for (size_t i = 1; i < call.args.size(); ++i) {
                const Type* ety = check_expr(call.args[i].get(), res, slice_ty->elem);
                if (ety && !is_assignable(slice_ty->elem, call.args[i].get(), res)) {
                    diag_.report_error(call.args[i]->span,
                                       std::format("cannot append '{}' to '{}'", ety->name, slice_ty->name));
                }
            }
            res.calls[&call] = ResolvedCall{ResolvedCall::Kind::BuiltinAppend, nullptr, false, false, nullptr};
            return slice_ty;
        }

        // A function or variable named grow hides the builtin.
        if (id->name == "grow" && !lookup_var(id->name).has_value() &&
            !res.packages[current_pkg_id_].funcs.contains(id->name) &&
            !res.packages[current_pkg_id_].generic_funcs.contains(id->name)) {
            if (call.args.size() != 2) {
                diag_.report_error(call_expr->span, "builtin 'grow' expects 2 arguments (slice or map, count)");
                return nullptr;
            }
            const Type* target_ty = check_expr(call.args[0].get(), res);
            const Type* n_ty = check_expr(call.args[1].get(), res, res.types.i64_t());
            if (!target_ty || !n_ty) return nullptr;
            if (!target_ty->is_slice() && !target_ty->is_map()) {
                diag_.report_error(call.args[0]->span,
                                   std::format("'grow' requires slice or map, got '{}'", target_ty->name));
                return nullptr;
            }
            if (!n_ty->is_plain_integer()) {
                diag_.report_error(call.args[1]->span,
                                   std::format("'grow' count must be integer, got '{}'", n_ty->name));
                return nullptr;
            }
            res.calls[&call] = ResolvedCall{ResolvedCall::Kind::BuiltinGrow, nullptr, false, false, nullptr};
            return target_ty->is_slice() ? target_ty : res.types.void_t();
        }

        // A function or variable named shrink hides the builtin.
        if (id->name == "shrink" && !lookup_var(id->name).has_value() &&
            !res.packages[current_pkg_id_].funcs.contains(id->name) &&
            !res.packages[current_pkg_id_].generic_funcs.contains(id->name)) {
            if (call.args.size() != 1) {
                diag_.report_error(call_expr->span, "builtin 'shrink' expects exactly 1 argument (map)");
                return nullptr;
            }
            const Type* map_ty = check_expr(call.args[0].get(), res);
            if (!map_ty) return nullptr;
            if (!map_ty->is_map()) {
                diag_.report_error(call.args[0]->span,
                                   std::format("'shrink' requires a map, got '{}'", map_ty->name));
                return nullptr;
            }
            res.calls[&call] = ResolvedCall{ResolvedCall::Kind::BuiltinShrink, nullptr, false, false, nullptr};
            return res.types.bool_t();
        }

        if (id->name == "delete") {
            if (call.args.size() != 2) {
                diag_.report_error(call_expr->span, "builtin 'delete' expects 2 arguments (map, key)");
                return nullptr;
            }
            const Type* map_ty = check_expr(call.args[0].get(), res);
            if (!map_ty) return nullptr;
            if (!map_ty->is_map()) {
                diag_.report_error(call.args[0]->span,
                                   std::format("first argument to 'delete' must be a map, got '{}'", map_ty->name));
                return nullptr;
            }
            const Type* key_ty = check_expr(call.args[1].get(), res, map_ty->key);
            if (key_ty && !is_assignable(map_ty->key, call.args[1].get(), res)) {
                diag_.report_error(call.args[1]->span,
                                   std::format("cannot use '{}' as map key of type '{}'", key_ty->name, map_ty->key->name));
            }
            res.calls[&call] = ResolvedCall{ResolvedCall::Kind::BuiltinDelete, nullptr, false, false, nullptr};
            return res.types.void_t();
        }

        if (id->name == "copy") {
            if (call.args.size() != 2) {
                diag_.report_error(call_expr->span, "builtin 'copy' expects 2 arguments (dst, src)");
                return nullptr;
            }
            const Type* dst_ty = check_expr(call.args[0].get(), res);
            if (!dst_ty) return nullptr;
            if (!dst_ty->is_slice()) {
                diag_.report_error(call.args[0]->span,
                                   std::format("first argument to 'copy' must be a slice, got '{}'", dst_ty->name));
                return nullptr;
            }
            const Type* src_ty = check_expr(call.args[1].get(), res, dst_ty);
            if (!src_ty) return nullptr;
            bool ok = (src_ty == dst_ty) ||
                      (dst_ty->elem == res.types.u8_t() && src_ty->is_string());
            if (!ok) {
                diag_.report_error(call.args[1]->span,
                                   std::format("cannot copy '{}' into '{}'", src_ty->name, dst_ty->name));
                return nullptr;
            }
            res.calls[&call] = ResolvedCall{ResolvedCall::Kind::BuiltinCopy, nullptr, false, false, nullptr};
            return res.types.i64_t();
        }

        if (id->name == "panic") {
            if (call.args.size() != 1) {
                diag_.report_error(call_expr->span, "builtin 'panic' expects exactly 1 argument");
                return nullptr;
            }
            const Type* arg_ty = check_expr(call.args[0].get(), res);
            if (!arg_ty) return nullptr;
            const Type* err_ty = res.types.error_t();
            bool ok = arg_ty->is_string() || arg_ty->is_nil() || arg_ty->is_bool() ||
                      arg_ty->is_numeric() || (arg_ty == err_ty);
            if (!ok && satisfies_interface(arg_ty, err_ty, res)) {
                res.iface_coercions[call.args[0].get()] = err_ty;
                ok = true;
            }
            if (!ok) {
                diag_.report_error(call.args[0]->span,
                                   std::format("panic argument of type '{}' must be str, error, numeric, bool, or nil",
                                               arg_ty->name));
                return nullptr;
            }
            res.calls[&call] = ResolvedCall{ResolvedCall::Kind::BuiltinPanic, nullptr, false, false, nullptr};
            return res.types.void_t();
        }

        if (!lookup_var(id->name).has_value()) {
            const PackageSema& cur_pkg = res.packages[current_pkg_id_];
            if (auto eit = cur_pkg.named_enums.find(id->name); eit != cur_pkg.named_enums.end()) {
                return check_enum_conversion(call, call_expr, eit->second, res);
            }
            if (auto ait = cur_pkg.type_aliases.find(id->name); ait != cur_pkg.type_aliases.end()) {
                const Type* aliased = resolve_type_alias(current_pkg_id_, ait->second, call.callee->span, res);
                if (!aliased) return nullptr;
                if (aliased->is_enum()) {
                    return check_enum_conversion(call, call_expr, aliased, res);
                }
                if (!aliased->is_void() && !aliased->is_interface()) {
                    if (call.args.size() != 1) {
                        diag_.report_error(call_expr->span,
                                           std::format("type conversion '{}' expects 1 argument", id->name));
                        return nullptr;
                    }
                    const Type* src_ty = check_expr(call.args[0].get(), res, aliased);
                    if (!src_ty) return nullptr;
                    if (aliased->is_any() && is_assignable(aliased, call.args[0].get(), res)) {
                        res.calls[&call] = ResolvedCall{ResolvedCall::Kind::Conversion, nullptr, false, false, aliased};
                        return aliased;
                    }
                    bool ok = (src_ty == aliased) ||
                              (src_ty->is_numeric() && aliased->is_plain_numeric()) ||
                              (aliased->is_string() && src_ty->is_slice() && src_ty->elem == res.types.u8_t());
                    if (!ok) {
                        diag_.report_error(call_expr->span,
                                           std::format("cannot convert '{}' to '{}'", src_ty->name, aliased->name));
                        return nullptr;
                    }
                    res.calls[&call] = ResolvedCall{ResolvedCall::Kind::Conversion, nullptr, false, false, aliased};
                    return aliased;
                }
            }
        }
        const Type* conv_target = res.types.lookup_builtin(id->name);
        if (conv_target != nullptr && (conv_target->is_void() || conv_target->is_interface())) {
            conv_target = nullptr;
        }
        if (conv_target == nullptr && !lookup_var(id->name).has_value()) {
            for (auto it = type_param_scopes_.rbegin(); it != type_param_scopes_.rend(); ++it) {
                if (auto found = it->find(id->name); found != it->end()) {
                    conv_target = found->second;
                    break;
                }
            }
        }
        if (conv_target != nullptr && !conv_target->is_void() && !conv_target->is_interface()) {
            if (call.args.size() != 1) {
                diag_.report_error(call_expr->span,
                                   std::format("type conversion '{}' expects 1 argument", id->name));
                return nullptr;
            }
            const Type* src_ty = check_expr(call.args[0].get(), res, conv_target);
            if (!src_ty) return nullptr;
            if (conv_target->is_any() && is_assignable(conv_target, call.args[0].get(), res)) {
                res.calls[&call] = ResolvedCall{ResolvedCall::Kind::Conversion, nullptr, false, false, conv_target};
                return conv_target;
            }
            bool ok = (src_ty == conv_target) ||
                      (src_ty->is_numeric() && conv_target->is_plain_numeric()) ||
                      (conv_target->is_string() && src_ty->is_slice() && src_ty->elem == res.types.u8_t());
            if (!ok) {
                diag_.report_error(call_expr->span,
                                   std::format("cannot convert '{}' to '{}'", src_ty->name, conv_target->name));
                return nullptr;
            }
            res.calls[&call] = ResolvedCall{ResolvedCall::Kind::Conversion, nullptr, false, false, conv_target};
            return conv_target;
        }

        // Check local/global variable first (closure or function value)
        if (lookup_var(id->name).has_value()) {
            const Type* callee_ty = check_expr(call.callee.get(), res);
            if (!callee_ty) return nullptr;
            if (!callee_ty->is_func()) {
                diag_.report_error(call.callee->span,
                                   std::format("cannot call non-function of type '{}'", callee_ty->name));
                return nullptr;
            }
            check_call_args(callee_ty->func_params, callee_ty->func_variadic, call, call_expr, id->name, res);
            res.calls[&call] = ResolvedCall{ResolvedCall::Kind::ClosureCall, nullptr, false, false, nullptr};
            return callee_ty->func_return;
        }

        const PackageSema& cur = res.packages[current_pkg_id_];
        auto fn_it = cur.funcs.find(id->name);
        if (fn_it == cur.funcs.end()) {
            auto g_it = cur.generic_funcs.find(id->name);
            if (g_it == cur.generic_funcs.end()) {
                diag_.report_error(call.callee->span, std::format("undefined function '{}'", id->name));
                return nullptr;
            }
            const FuncDecl* tmpl = g_it->second;
            if (!check_generic_arg_count(*tmpl, call, call_expr, std::format("function '{}'", id->name))) {
                return nullptr;
            }
            const std::unordered_map<std::string, size_t>* f_imps = nullptr;
            if (auto iit = cur.decl_file_imports.find(tmpl); iit != cur.decl_file_imports.end()) {
                f_imps = iit->second;
            } else {
                f_imps = current_file_imports_;
            }
            std::unordered_map<std::string, const Type*> bindings;
            std::vector<const Type*> ordered_args;
            std::vector<bool> checked_args;
            if (!check_and_infer_generic_call_args(tmpl, current_pkg_id_, f_imps, call, {},
                                                   bindings, ordered_args, checked_args, call_expr->span, res)) {
                return nullptr;
            }
            if (!check_type_param_constraints(tmpl->type_params, ordered_args, call_expr->span, res)) {
                return nullptr;
            }
            const FuncDecl* inst = instantiate_generic_func(
                tmpl, current_pkg_id_, f_imps, std::move(bindings), ordered_args, "", call_expr->span, res);
            const FuncSig& sig = res.func_sigs.at(inst);
            check_call_args(sig.params, sig.is_variadic, call, call_expr, id->name, res, &checked_args);
            res.calls[&call] = ResolvedCall{direct_call_kind(cur, *inst), inst, false, false, nullptr};
            return sig.return_type;
        }
        const FuncDecl* fn = fn_it->second;
        const FuncSig& sig = res.func_sigs.at(fn);
        ResolvedCall::Kind call_kind = ResolvedCall::Kind::DirectFunc;
        if (sig.is_intrinsic) {
            auto ikind = classify_intrinsic(cur, *fn);
            if (!ikind) {
                diag_.report_error(call.callee->span,
                                   std::format("unknown compiler intrinsic '{}'", id->name));
                return sig.return_type;
            }
            if (*ikind == ResolvedCall::Kind::BuiltinFmtPrintf || *ikind == ResolvedCall::Kind::BuiltinFmtSprintf) {
                return check_fmt_call(call, call_expr, *ikind, res);
            }
            if (*ikind == ResolvedCall::Kind::IntrinsicTaskStart) {
                res.uses_spawn = true;
            }
            if (*ikind == ResolvedCall::Kind::IntrinsicSourceCaller) {
                check_source_caller(call, res);
            }
            call_kind = *ikind;
        }
        check_call_args(sig.params, sig.is_variadic, call, call_expr, id->name, res);
        res.calls[&call] = ResolvedCall{call_kind, fn, false, false, nullptr};
        return sig.return_type;
    }

    if (const auto* fe = std::get_if<FieldExpr>(&call.callee->node)) {
        // Check if qualified package symbol/function call: pkg.fn_name(...)
        if (const auto* pkg_id_expr = std::get_if<IdentExpr>(&fe->base->node)) {
            if (!lookup_var(pkg_id_expr->name).has_value()) {
                if (auto dep_id = lookup_import(pkg_id_expr->name)) {
                    const PackageSema& dep = res.packages[*dep_id];
                    if (dep.globals.contains(fe->field)) {
                        const Type* callee_ty = check_expr(call.callee.get(), res);
                        if (!callee_ty) return nullptr;
                        if (!callee_ty->is_func()) {
                            diag_.report_error(call.callee->span,
                                               std::format("cannot call non-function '{}.{}' of type '{}'",
                                                           pkg_id_expr->name, fe->field, callee_ty->name));
                            return nullptr;
                        }
                        check_call_args(callee_ty->func_params, callee_ty->func_variadic, call, call_expr, fe->field, res);
                        res.calls[&call] = ResolvedCall{ResolvedCall::Kind::ClosureCall, nullptr, false, false, nullptr};
                        return callee_ty->func_return;
                    }
                    auto fn_it = dep.funcs.find(fe->field);
                    if (fn_it == dep.funcs.end()) {
                        auto g_it = dep.generic_funcs.find(fe->field);
                        if (g_it == dep.generic_funcs.end()) {
                            diag_.report_error(call.callee->span,
                                               std::format("package '{}' has no function '{}'",
                                                           pkg_id_expr->name, fe->field));
                            return nullptr;
                        }
                        const FuncDecl* tmpl = g_it->second;
                        if (!tmpl->is_public) {
                            diag_.report_error(call.callee->span,
                                               std::format("cannot call private function '{}.{}'",
                                                           pkg_id_expr->name, fe->field));
                            return nullptr;
                        }
                        if (!check_generic_arg_count(
                                *tmpl, call, call_expr,
                                std::format("function '{}.{}'", pkg_id_expr->name, fe->field))) {
                            return nullptr;
                        }
                        const std::unordered_map<std::string, size_t>* f_imps = nullptr;
                        if (auto iit = dep.decl_file_imports.find(tmpl); iit != dep.decl_file_imports.end()) {
                            f_imps = iit->second;
                        }
                        std::unordered_map<std::string, const Type*> bindings;
                        std::vector<const Type*> ordered_args;
                        std::vector<bool> checked_args;
                        if (!check_and_infer_generic_call_args(tmpl, *dep_id, f_imps, call, {},
                                                               bindings, ordered_args, checked_args, call_expr->span, res)) {
                            return nullptr;
                        }
                        if (!check_type_param_constraints(tmpl->type_params, ordered_args, call_expr->span, res)) {
                            return nullptr;
                        }
                        const FuncDecl* inst = instantiate_generic_func(
                            tmpl, *dep_id, f_imps, std::move(bindings), ordered_args, "", call_expr->span, res);
                        const FuncSig& sig = res.func_sigs.at(inst);
                        check_call_args(sig.params, sig.is_variadic, call, call_expr, fe->field, res, &checked_args);
                        res.calls[&call] = ResolvedCall{direct_call_kind(dep, *inst), inst, false, false, nullptr};
                        return sig.return_type;
                    }
                    const FuncDecl* fn = fn_it->second;
                    const FuncSig& sig = res.func_sigs.at(fn);
                    if (!sig.is_public) {
                        diag_.report_error(call.callee->span,
                                           std::format("cannot call private function '{}.{}'",
                                                       pkg_id_expr->name, fe->field));
                        return sig.return_type;
                    }
                    ResolvedCall::Kind call_kind = ResolvedCall::Kind::DirectFunc;
                    if (sig.is_intrinsic) {
                        auto ikind = classify_intrinsic(dep, *fn);
                        if (!ikind) {
                            diag_.report_error(call.callee->span,
                                               std::format("unknown compiler intrinsic '{}.{}'",
                                                           pkg_id_expr->name, fe->field));
                            return sig.return_type;
                        }
                        if (*ikind == ResolvedCall::Kind::BuiltinFmtPrintf ||
                            *ikind == ResolvedCall::Kind::BuiltinFmtSprintf) {
                            return check_fmt_call(call, call_expr, *ikind, res);
                        }
                        if (*ikind == ResolvedCall::Kind::IntrinsicTaskStart) {
                            res.uses_spawn = true;
                        }
                        if (*ikind == ResolvedCall::Kind::IntrinsicSourceCaller) {
                            check_source_caller(call, res);
                        }
                        call_kind = *ikind;
                    }
                    check_call_args(sig.params, sig.is_variadic, call, call_expr, fe->field, res);
                    res.calls[&call] = ResolvedCall{call_kind, fn, false, false, nullptr};
                    return sig.return_type;
                }
            }
        }

        // Method call or callable struct field: recv.method(args...)
        const Type* recv_ty = check_expr(fe->base.get(), res);
        if (!recv_ty) return nullptr;

        if (recv_ty->is_interface()) {
            const InterfaceInfo* iinfo = recv_ty->interface_info;
            auto imit = iinfo->method_map.find(fe->field);
            if (imit == iinfo->method_map.end()) {
                diag_.report_error(call.callee->span,
                                   std::format("interface '{}' has no method '{}'", iinfo->name, fe->field));
                return nullptr;
            }
            size_t midx = imit->second;
            const InterfaceMethodSig& msig = iinfo->methods[midx];
            check_call_args(msig.params, msig.is_variadic, call, call_expr, fe->field, res);
            res.calls[&call] = ResolvedCall{ResolvedCall::Kind::InterfaceCall, nullptr, false, false, nullptr,
                                            recv_ty, midx};
            return msig.return_type;
        }

        bool field_auto_deref = recv_ty->is_pointer();
        const Type* base_ty = field_auto_deref ? recv_ty->elem : recv_ty;
        if (!base_ty || !base_ty->can_have_methods()) {
            diag_.report_error(fe->base->span,
                               std::format("type '{}' has no methods or fields", recv_ty->name));
            return nullptr;
        }
        const bool is_enum = base_ty->is_enum();
        const std::string_view kind_word = is_enum ? "enum" : "struct";
        const size_t owner_pkg_id = base_ty->type_owner_pkg_id();
        const auto& methods = base_ty->type_methods();

        // Check callable struct field first
        if (base_ty->is_user_struct()) {
            const StructInfo* sinfo = base_ty->struct_info;
            if (auto fit = sinfo->field_map.find(fe->field); fit != sinfo->field_map.end()) {
                size_t fidx = fit->second;
                if (owner_pkg_id != current_pkg_id_ && !sinfo->fields[fidx].is_public) {
                    diag_.report_error(call.callee->span,
                                       std::format("cannot access private field '{}' of struct '{}'",
                                                   fe->field, base_ty->name));
                }
                const Type* fty = sinfo->fields[fidx].type;
                res.fields[fe] = ResolvedField{base_ty, fidx, field_auto_deref};
                res.expr_types[call.callee.get()] = fty;
                if (!fty->is_func()) {
                    diag_.report_error(call.callee->span,
                                       std::format("cannot call field '{}' of non-function type '{}'",
                                                   fe->field, fty->name));
                    return nullptr;
                }
                check_call_args(fty->func_params, fty->func_variadic, call, call_expr, fe->field, res);
                res.calls[&call] = ResolvedCall{ResolvedCall::Kind::ClosureCall, nullptr, false, false, nullptr};
                return fty->func_return;
            }
        }

        auto m_it = methods.find(fe->field);
        if (m_it == methods.end()) {
            auto gm_it = generic_methods_.find(std::make_pair(base_ty, fe->field));
            if (gm_it == generic_methods_.end()) {
                if (is_enum && fe->field == "name") {
                    if (!call.args.empty() || call.spread) {
                        diag_.report_error(call_expr->span, "built-in enum method 'name' takes 0 arguments");
                        return nullptr;
                    }
                    res.calls[&call] = ResolvedCall{ResolvedCall::Kind::BuiltinEnumName, nullptr, false,
                                                    field_auto_deref, base_ty};
                    return res.types.string_t();
                }
                diag_.report_error(call.callee->span,
                                   std::format("{} '{}' has no method '{}'", kind_word, base_ty->name, fe->field));
                return nullptr;
            }
            const GenericMethodTemplate& gm = gm_it->second;
            const FuncDecl* tmpl = gm.decl;
            if (owner_pkg_id != current_pkg_id_ && !tmpl->is_public) {
                diag_.report_error(call.callee->span,
                                   std::format("cannot call private generic method '{}' on {} '{}'",
                                               fe->field, kind_word, base_ty->name));
            }
            if (!check_generic_arg_count(*tmpl, call, call_expr, std::format("method '{}'", fe->field))) {
                return nullptr;
            }
            const std::unordered_map<std::string, size_t>* f_imps = nullptr;
            const PackageSema& owner_pkg = res.packages[gm.pkg_id];
            if (auto iit = owner_pkg.decl_file_imports.find(tmpl); iit != owner_pkg.decl_file_imports.end()) {
                f_imps = iit->second;
            } else if (gm.pkg_id == current_pkg_id_) {
                f_imps = current_file_imports_;
            }
            std::unordered_map<std::string, const Type*> bindings;
            std::vector<const Type*> ordered_args;
            std::vector<bool> checked_args;
            if (!check_and_infer_generic_call_args(tmpl, gm.pkg_id, f_imps, call, gm.receiver_bindings,
                                                   bindings, ordered_args, checked_args, call_expr->span, res)) {
                return nullptr;
            }
            if (!check_type_param_constraints(tmpl->type_params, ordered_args, call_expr->span, res)) {
                return nullptr;
            }
            const FuncDecl* inst = instantiate_generic_func(
                tmpl, gm.pkg_id, f_imps, std::move(bindings), method_cache_args(*base_ty, ordered_args),
                base_ty->name, call_expr->span, res);
            const FuncSig& sig = res.func_sigs.at(inst);
            // An unresolvable receiver (e.g. its struct name was redeclared) was already reported.
            if (!sig.receiver_type) return nullptr;

            bool auto_addr = false;
            bool auto_deref = false;
            if (sig.receiver_type->is_pointer() && !recv_ty->is_pointer()) {
                if (!is_addressable(fe->base.get(), res)) {
                    diag_.report_error(fe->base->span,
                                       std::format("cannot call pointer method '{}' on non-addressable value", fe->field));
                    return sig.return_type;
                }
                auto_addr = true;
                note_address_taken(fe->base.get(), res);
            } else if (!sig.receiver_type->is_pointer() && recv_ty->is_pointer()) {
                auto_deref = true;
            }
            check_call_args(sig.params, sig.is_variadic, call, call_expr, fe->field, res, &checked_args);
            res.calls[&call] = ResolvedCall{ResolvedCall::Kind::Method, inst, auto_addr, auto_deref, nullptr};
            return sig.return_type;
        }
        const FuncDecl* mfn = m_it->second;
        const FuncSig& sig = res.func_sigs.at(mfn);
        if (!sig.receiver_type) return nullptr; // unresolvable receiver, already reported
        if (owner_pkg_id != current_pkg_id_ && !sig.is_public) {
            diag_.report_error(call.callee->span,
                               std::format("cannot call private method '{}' on {} '{}'",
                                           fe->field, kind_word, base_ty->name));
        }

        bool auto_addr = false;
        bool auto_deref = false;
        if (sig.receiver_type->is_pointer() && !recv_ty->is_pointer()) {
            if (!is_addressable(fe->base.get(), res)) {
                diag_.report_error(fe->base->span,
                                   std::format("cannot call pointer method '{}' on non-addressable value", fe->field));
                return sig.return_type;
            }
            auto_addr = true;
            note_address_taken(fe->base.get(), res);
        } else if (!sig.receiver_type->is_pointer() && recv_ty->is_pointer()) {
            auto_deref = true;
        }

        check_call_args(sig.params, sig.is_variadic, call, call_expr, fe->field, res);
        res.calls[&call] = ResolvedCall{ResolvedCall::Kind::Method, mfn, auto_addr, auto_deref, nullptr};
        return sig.return_type;
    }

    if (const auto* gi = std::get_if<GenericInstExpr>(&call.callee->node)) {
        const FuncDecl* fn = nullptr;
        bool is_method = false;
        bool auto_addr = false;
        bool auto_deref = false;
        const Type* ret = check_generic_inst_expr(*gi, call.callee.get(), res, true,
                                                  &fn, &is_method, &auto_addr, &auto_deref);
        if (!ret || !fn) return nullptr;
        const FuncSig& sig = res.func_sigs.at(fn);
        check_call_args(sig.params, sig.is_variadic, call, call_expr, fn->name, res);
        res.calls[&call] = ResolvedCall{
            is_method ? ResolvedCall::Kind::Method : direct_call_kind(res.packages[sig.pkg_id], *fn),
            fn, auto_addr, auto_deref, nullptr};
        return sig.return_type;
    }

    // Any other callable expression: closure literal, call returning fn, index into []fn, etc.
    const Type* callee_ty = check_expr(call.callee.get(), res);
    if (!callee_ty) return nullptr;
    if (!callee_ty->is_func()) {
        diag_.report_error(call.callee->span,
                           std::format("expression of type '{}' is not callable", callee_ty->name));
        return nullptr;
    }
    check_call_args(callee_ty->func_params, callee_ty->func_variadic, call, call_expr, "function", res);
    res.calls[&call] = ResolvedCall{ResolvedCall::Kind::ClosureCall, nullptr, false, false, nullptr};
    return callee_ty->func_return;
}

} // namespace baf_lang
