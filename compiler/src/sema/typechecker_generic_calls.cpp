#include "sema/typechecker_internal.hpp"

#include <format>
#include <type_traits>
#include <unordered_set>
#include <utility>

namespace baf_lang {

using sema_detail::ContextGuard;
using sema_detail::method_cache_args;

namespace {

constexpr int kMaxPatternAliasDepth = 64;

struct AliasEnv {
    size_t pkg_id = 0;
    const std::unordered_map<std::string, size_t>* imports = nullptr;
    std::unordered_map<std::string, std::pair<const TypeExpr*, const AliasEnv*>> args;
    const SemaResult* res = nullptr;
    bool is_root = true;
};

bool lookup_alias_decl(const NamedTypeExpr& node, const AliasEnv& env,
                       size_t& out_pkg_id, const TypeAliasDecl*& out_decl,
                       const std::unordered_map<std::string, size_t>*& out_imports) {
    if (env.res == nullptr) return false;
    size_t target_pkg = env.pkg_id;
    const bool qualified = !node.pkg_alias.empty();
    if (qualified) {
        if (env.imports == nullptr) return false;
        auto it = env.imports->find(node.pkg_alias);
        if (it == env.imports->end()) return false;
        target_pkg = it->second;
    }
    const PackageSema& pkg = env.res->packages[target_pkg];
    const TypeAliasDecl* ta = nullptr;
    if (node.type_args.empty()) {
        if (auto it = pkg.type_aliases.find(node.name); it != pkg.type_aliases.end()) {
            ta = it->second;
        }
    } else {
        if (auto it = pkg.generic_type_aliases.find(node.name); it != pkg.generic_type_aliases.end()) {
            ta = it->second;
        }
    }
    if (ta == nullptr) return false;
    if (qualified && !ta->is_public) return false;
    if (ta->type_params.size() != node.type_args.size()) return false;
    out_pkg_id = target_pkg;
    out_decl = ta;
    if (auto iit = pkg.decl_file_imports.find(ta); iit != pkg.decl_file_imports.end()) {
        out_imports = iit->second;
    } else {
        out_imports = nullptr;
    }
    return true;
}

bool type_expr_has_unbound_tparam(const TypeExpr* te,
                                  const std::unordered_set<std::string>& tparam_names,
                                  const std::unordered_map<std::string, const Type*>& bindings) {
    if (!te) return false;
    return std::visit([&](const auto& node) -> bool {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, NamedTypeExpr>) {
            if (node.pkg_alias.empty() && node.type_args.empty() &&
                tparam_names.contains(node.name) && !bindings.contains(node.name)) {
                return true;
            }
            for (const auto& ta : node.type_args) {
                if (type_expr_has_unbound_tparam(ta.get(), tparam_names, bindings)) return true;
            }
            return false;
        } else if constexpr (std::is_same_v<T, PointerTypeExpr> || std::is_same_v<T, SliceTypeExpr> ||
                             std::is_same_v<T, ArrayTypeExpr>) {
            return type_expr_has_unbound_tparam(node.elem.get(), tparam_names, bindings);
        } else if constexpr (std::is_same_v<T, MapTypeExpr>) {
            return type_expr_has_unbound_tparam(node.key.get(), tparam_names, bindings) ||
                   type_expr_has_unbound_tparam(node.val.get(), tparam_names, bindings);
        } else if constexpr (std::is_same_v<T, FuncTypeExpr>) {
            for (const auto& p : node.params) {
                if (type_expr_has_unbound_tparam(p.get(), tparam_names, bindings)) return true;
            }
            return type_expr_has_unbound_tparam(node.return_type.get(), tparam_names, bindings);
        } else {
            for (const auto& el : node.elems) {
                if (type_expr_has_unbound_tparam(el.get(), tparam_names, bindings)) return true;
            }
            return false;
        }
    }, te->node);
}


bool unify_type_pattern(const TypeExpr* pat, const Type* actual,
                        const AliasEnv& env,
                        const std::unordered_set<std::string>& param_names,
                        std::unordered_map<std::string, const Type*>& out_bindings,
                        int depth = 0) {
    if (!pat || !actual || actual->is_nil() || depth >= kMaxPatternAliasDepth) return true;
    return std::visit([&](const auto& node) -> bool {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, NamedTypeExpr>) {
            if (node.pkg_alias.empty() && node.type_args.empty()) {
                if (auto ait = env.args.find(node.name); ait != env.args.end()) {
                    return unify_type_pattern(ait->second.first, actual, *ait->second.second,
                                              param_names, out_bindings, depth + 1);
                }
                if (env.is_root && param_names.contains(node.name)) {
                    auto it = out_bindings.find(node.name);
                    if (it != out_bindings.end()) {
                        return it->second == actual;
                    }
                    out_bindings.emplace(node.name, actual);
                    return true;
                }
            }
            size_t alias_pkg = 0;
            const TypeAliasDecl* ta = nullptr;
            const std::unordered_map<std::string, size_t>* alias_imports = nullptr;
            if (lookup_alias_decl(node, env, alias_pkg, ta, alias_imports)) {
                AliasEnv child{alias_pkg, alias_imports, {}, env.res, false};
                for (size_t i = 0; i < ta->type_params.size(); ++i) {
                    child.args.emplace(ta->type_params[i].name, std::make_pair(node.type_args[i].get(), &env));
                }
                return unify_type_pattern(ta->target.get(), actual, child, param_names, out_bindings, depth + 1);
            }
            if (!node.type_args.empty()) {
                if (actual->is_struct() && actual->struct_info->generic_template_name == node.name &&
                    actual->struct_info->generic_type_args.size() == node.type_args.size()) {
                    for (size_t i = 0; i < node.type_args.size(); ++i) {
                        if (!unify_type_pattern(node.type_args[i].get(), actual->struct_info->generic_type_args[i],
                                                env, param_names, out_bindings, depth + 1)) {
                            return false;
                        }
                    }
                } else if (actual->is_interface() &&
                           actual->interface_info->generic_template_name == node.name &&
                           actual->interface_info->generic_type_args.size() == node.type_args.size()) {
                    for (size_t i = 0; i < node.type_args.size(); ++i) {
                        if (!unify_type_pattern(node.type_args[i].get(), actual->interface_info->generic_type_args[i],
                                                env, param_names, out_bindings, depth + 1)) {
                            return false;
                        }
                    }
                }
            }
            return true;
        } else if constexpr (std::is_same_v<T, PointerTypeExpr>) {
            return actual->is_pointer() ? unify_type_pattern(node.elem.get(), actual->elem, env, param_names, out_bindings, depth + 1) : true;
        } else if constexpr (std::is_same_v<T, SliceTypeExpr>) {
            return actual->is_slice() ? unify_type_pattern(node.elem.get(), actual->elem, env, param_names, out_bindings, depth + 1) : true;
        } else if constexpr (std::is_same_v<T, ArrayTypeExpr>) {
            return actual->is_array() ? unify_type_pattern(node.elem.get(), actual->elem, env, param_names, out_bindings, depth + 1) : true;
        } else if constexpr (std::is_same_v<T, MapTypeExpr>) {
            if (!actual->is_map()) return true;
            return unify_type_pattern(node.key.get(), actual->key, env, param_names, out_bindings, depth + 1) &&
                   unify_type_pattern(node.val.get(), actual->val, env, param_names, out_bindings, depth + 1);
        } else if constexpr (std::is_same_v<T, FuncTypeExpr>) {
            if (!actual->is_func() || actual->func_params.size() != node.params.size() ||
                actual->func_variadic != node.is_variadic) {
                return true;
            }
            for (size_t i = 0; i < node.params.size(); ++i) {
                const Type* param = actual->func_params[i];
                if (node.is_variadic && i + 1 == node.params.size()) {
                    param = param->elem; // the pattern names the element type
                }
                if (!unify_type_pattern(node.params[i].get(), param, env, param_names, out_bindings, depth + 1)) {
                    return false;
                }
            }
            if (node.return_type) {
                return unify_type_pattern(node.return_type.get(), actual->func_return, env, param_names, out_bindings, depth + 1);
            }
            return true;
        } else {
            if (!actual->is_tuple() || actual->tuple_elems.size() != node.elems.size()) return true;
            for (size_t i = 0; i < node.elems.size(); ++i) {
                if (!unify_type_pattern(node.elems[i].get(), actual->tuple_elems[i], env, param_names, out_bindings, depth + 1)) {
                    return false;
                }
            }
            return true;
        }
    }, pat->node);
}

bool pattern_has_unbound(const TypeExpr* te, const AliasEnv& env,
                         const std::unordered_set<std::string>& tparam_names,
                         const std::unordered_map<std::string, const Type*>& bindings,
                         int depth = 0) {
    if (!te || depth >= kMaxPatternAliasDepth) return false;
    return std::visit([&](const auto& node) -> bool {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, NamedTypeExpr>) {
            if (node.pkg_alias.empty() && node.type_args.empty()) {
                if (auto ait = env.args.find(node.name); ait != env.args.end()) {
                    return pattern_has_unbound(ait->second.first, *ait->second.second, tparam_names, bindings, depth + 1);
                }
                if (env.is_root && tparam_names.contains(node.name) && !bindings.contains(node.name)) {
                    return true;
                }
            }
            for (const auto& ta : node.type_args) {
                if (pattern_has_unbound(ta.get(), env, tparam_names, bindings, depth + 1)) return true;
            }
            return false;
        } else if constexpr (std::is_same_v<T, PointerTypeExpr> || std::is_same_v<T, SliceTypeExpr> ||
                             std::is_same_v<T, ArrayTypeExpr>) {
            return pattern_has_unbound(node.elem.get(), env, tparam_names, bindings, depth + 1);
        } else if constexpr (std::is_same_v<T, MapTypeExpr>) {
            return pattern_has_unbound(node.key.get(), env, tparam_names, bindings, depth + 1) ||
                   pattern_has_unbound(node.val.get(), env, tparam_names, bindings, depth + 1);
        } else if constexpr (std::is_same_v<T, FuncTypeExpr>) {
            for (const auto& p : node.params) {
                if (pattern_has_unbound(p.get(), env, tparam_names, bindings, depth + 1)) return true;
            }
            return pattern_has_unbound(node.return_type.get(), env, tparam_names, bindings, depth + 1);
        } else {
            for (const auto& el : node.elems) {
                if (pattern_has_unbound(el.get(), env, tparam_names, bindings, depth + 1)) return true;
            }
            return false;
        }
    }, te->node);
}

} // namespace

bool TypeChecker::infer_type_args(const std::vector<TypeParam>& tparams,
                                  const std::vector<Param>& params,
                                  const std::vector<const Type*>& arg_types,
                                  const std::unordered_map<std::string, const Type*>& initial_bindings,
                                  std::unordered_map<std::string, const Type*>& out_bindings,
                                  std::vector<const Type*>& out_ordered_args,
                                  SourceSpan span) {
    out_bindings = initial_bindings;
    std::unordered_set<std::string> param_names;
    for (const auto& tp : tparams) {
        param_names.insert(tp.name);
    }

    AliasEnv root_env{current_pkg_id_, current_file_imports_, {}, nullptr, true};
    for (size_t i = 0; i < params.size() && i < arg_types.size(); ++i) {
        if (!unify_type_pattern(params[i].type.get(), arg_types[i], root_env, param_names, out_bindings)) {
            diag_.report_error(span, "conflicting inferred type arguments in generic call");
            return false;
        }
    }

    out_ordered_args.clear();
    out_ordered_args.reserve(tparams.size());
    for (const auto& tp : tparams) {
        auto it = out_bindings.find(tp.name);
        if (it == out_bindings.end() || it->second == nullptr) {
            diag_.report_error(span, std::format("cannot infer type argument '{}' (specify '<...>' explicitly)", tp.name));
            return false;
        }
        out_ordered_args.push_back(it->second);
    }
    return true;
}

TypeChecker::ClosureHint TypeChecker::build_closure_hint(
    const TypeExpr* pat, size_t tmpl_pkg_id,
    const std::unordered_map<std::string, size_t>* tmpl_imports,
    const std::unordered_set<std::string>& tparam_names,
    const std::unordered_map<std::string, const Type*>& bindings,
    SemaResult& res) {
    ClosureHint ch;
    if (!pat) return ch;
    // Unwrap non-generic or generic type aliases (e.g. iter.Seq<T>) to find a FuncTypeExpr.
    // Keep AliasEnv chain alive on a vector/list so pointers into parent args stay valid.
    std::vector<std::unique_ptr<AliasEnv>> envs;
    envs.push_back(std::make_unique<AliasEnv>(AliasEnv{tmpl_pkg_id, tmpl_imports, {}, &res, true}));
    const AliasEnv* cur_env = envs.back().get();
    const TypeExpr* cur_pat = pat;
    for (int depth = 0; depth < kMaxPatternAliasDepth; ++depth) {
        const auto* nte = std::get_if<NamedTypeExpr>(&cur_pat->node);
        if (!nte) break;
        if (nte->pkg_alias.empty() && nte->type_args.empty()) {
            if (auto ait = cur_env->args.find(nte->name); ait != cur_env->args.end()) {
                cur_pat = ait->second.first;
                cur_env = ait->second.second;
                continue;
            }
        }
        size_t alias_pkg = 0;
        const TypeAliasDecl* ta = nullptr;
        const std::unordered_map<std::string, size_t>* alias_imports = nullptr;
        if (!lookup_alias_decl(*nte, *cur_env, alias_pkg, ta, alias_imports)) break;
        auto child = std::make_unique<AliasEnv>(AliasEnv{alias_pkg, alias_imports, {}, &res, false});
        for (size_t i = 0; i < ta->type_params.size(); ++i) {
            child->args.emplace(ta->type_params[i].name, std::make_pair(nte->type_args[i].get(), cur_env));
        }
        cur_env = child.get();
        envs.push_back(std::move(child));
        cur_pat = ta->target.get();
    }
    const auto* fte = std::get_if<FuncTypeExpr>(&cur_pat->node);
    if (!fte) return ch;

    auto resolve_in_env = [&](auto& self, const TypeExpr* te, const AliasEnv& e, int depth) -> const Type* {
        if (!te || depth >= kMaxPatternAliasDepth) return nullptr;
        if (const auto* nte = std::get_if<NamedTypeExpr>(&te->node)) {
            if (nte->pkg_alias.empty() && nte->type_args.empty()) {
                if (auto ait = e.args.find(nte->name); ait != e.args.end()) {
                    return self(self, ait->second.first, *ait->second.second, depth + 1);
                }
            }
            if (nte->pkg_alias.empty() && nte->type_args.empty() && e.is_root &&
                tparam_names.contains(nte->name)) {
                auto bit = bindings.find(nte->name);
                return bit != bindings.end() ? bit->second : nullptr;
            }
            size_t alias_pkg = 0;
            const TypeAliasDecl* ta = nullptr;
            const std::unordered_map<std::string, size_t>* alias_imports = nullptr;
            if (lookup_alias_decl(*nte, e, alias_pkg, ta, alias_imports)) {
                AliasEnv child{alias_pkg, alias_imports, {}, &res, false};
                for (size_t i = 0; i < ta->type_params.size(); ++i) {
                    child.args.emplace(ta->type_params[i].name, std::make_pair(nte->type_args[i].get(), &e));
                }
                return self(self, ta->target.get(), child, depth + 1);
            }
            if (!e.is_root && !nte->type_args.empty()) {
                // Handle composite generic types with alias args inside an alias body via TypeExpr resolution only when concrete.
                if (pattern_has_unbound(te, e, tparam_names, bindings)) return nullptr;
                std::vector<const Type*> resolved_args;
                resolved_args.reserve(nte->type_args.size());
                for (const auto& a : nte->type_args) {
                    const Type* rt = self(self, a.get(), e, depth + 1);
                    if (!rt) return nullptr;
                    resolved_args.push_back(rt);
                }
                ContextGuard guard(current_pkg_id_, e.pkg_id, current_file_imports_, e.imports, type_param_scopes_);
                if (!nte->pkg_alias.empty()) {
                    auto dep_id = lookup_import(nte->pkg_alias);
                    if (!dep_id) return nullptr;
                    const PackageSema& dep = res.packages[*dep_id];
                    if (dep.generic_structs.contains(nte->name)) {
                        return instantiate_generic_struct(*dep_id, nte->name, resolved_args, te->span, res);
                    }
                    if (dep.generic_interfaces.contains(nte->name)) {
                        return instantiate_generic_interface(*dep_id, nte->name, resolved_args, te->span, res);
                    }
                    if (dep.generic_enums.contains(nte->name)) {
                        return instantiate_generic_enum(*dep_id, nte->name, resolved_args, te->span, res);
                    }
                    return nullptr;
                }
                const PackageSema& cur = res.packages[e.pkg_id];
                if (cur.generic_structs.contains(nte->name)) {
                    return instantiate_generic_struct(e.pkg_id, nte->name, resolved_args, te->span, res);
                }
                if (cur.generic_interfaces.contains(nte->name)) {
                    return instantiate_generic_interface(e.pkg_id, nte->name, resolved_args, te->span, res);
                }
                if (cur.generic_enums.contains(nte->name)) {
                    return instantiate_generic_enum(e.pkg_id, nte->name, resolved_args, te->span, res);
                }
                return nullptr;
            }
        } else if (const auto* f = std::get_if<FuncTypeExpr>(&te->node)) {
            std::vector<const Type*> params;
            params.reserve(f->params.size());
            for (const auto& p : f->params) {
                const Type* pt = self(self, p.get(), e, depth + 1);
                if (!pt) return nullptr;
                params.push_back(pt);
            }
            if (f->is_variadic && !params.empty()) {
                params.back() = res.types.slice_of(params.back());
            }
            const Type* ret = f->return_type ? self(self, f->return_type.get(), e, depth + 1) : res.types.void_t();
            if (!ret) return nullptr;
            return res.types.func_of(std::move(params), ret, f->is_variadic);
        } else if (const auto* p = std::get_if<PointerTypeExpr>(&te->node)) {
            const Type* el = self(self, p->elem.get(), e, depth + 1);
            return el ? res.types.ptr_to(el) : nullptr;
        } else if (const auto* s = std::get_if<SliceTypeExpr>(&te->node)) {
            const Type* el = self(self, s->elem.get(), e, depth + 1);
            return el ? res.types.slice_of(el) : nullptr;
        } else if (const auto* m = std::get_if<MapTypeExpr>(&te->node)) {
            const Type* k = self(self, m->key.get(), e, depth + 1);
            const Type* v = self(self, m->val.get(), e, depth + 1);
            return (k && v) ? res.types.map_of(k, v) : nullptr;
        } else if (const auto* t = std::get_if<TupleTypeExpr>(&te->node)) {
            std::vector<const Type*> elems;
            elems.reserve(t->elems.size());
            for (const auto& el : t->elems) {
                const Type* et = self(self, el.get(), e, depth + 1);
                if (!et) return nullptr;
                elems.push_back(et);
            }
            return res.types.tuple_of(std::move(elems));
        }
        if (pattern_has_unbound(te, e, tparam_names, bindings)) return nullptr;
        ContextGuard guard(current_pkg_id_, e.pkg_id, current_file_imports_, e.imports, type_param_scopes_);
        if (e.is_root) type_param_scopes_.push_back(bindings);
        return resolve_type_expr(te, res);
    };

    ch.has_param_hints = true;
    ch.param_types.reserve(fte->params.size());
    for (const auto& p : fte->params) {
        if (!pattern_has_unbound(p.get(), *cur_env, tparam_names, bindings)) {
            const Type* param = resolve_in_env(resolve_in_env, p.get(), *cur_env, 0);
            if (fte->is_variadic && &p == &fte->params.back() && param != nullptr) {
                param = res.types.slice_of(param);
            }
            ch.param_types.push_back(param);
        } else {
            ch.param_types.push_back(nullptr);
        }
    }
    if (fte->return_type == nullptr) {
        ch.has_return_hint = true;
        ch.return_type = res.types.void_t();
    } else if (!pattern_has_unbound(fte->return_type.get(), *cur_env, tparam_names, bindings)) {
        ch.has_return_hint = true;
        ch.return_type = resolve_in_env(resolve_in_env, fte->return_type.get(), *cur_env, 0);
    }
    return ch;
}


bool TypeChecker::check_and_infer_generic_call_args(
    const FuncDecl* tmpl, size_t tmpl_pkg_id,
    const std::unordered_map<std::string, size_t>* tmpl_imports,
    const CallExpr& call,
    const std::unordered_map<std::string, const Type*>& initial_bindings,
    std::unordered_map<std::string, const Type*>& out_bindings,
    std::vector<const Type*>& out_ordered_args,
    std::vector<bool>& out_checked,
    SourceSpan call_span, SemaResult& res) {
    out_bindings = initial_bindings;
    out_checked.assign(call.args.size(), false);
    std::unordered_set<std::string> param_names;
    for (const auto& tp : tmpl->type_params) {
        param_names.insert(tp.name);
    }

    // Each argument binds to a parameter's type pattern. The arguments past the
    // fixed parameters of a variadic template bind to its element type, and a
    // spread `...xs` argument binds its element type to it.
    const bool variadic = !tmpl->params.empty() && tmpl->params.back().is_variadic;
    const auto pattern = [&](size_t i) -> const TypeExpr* {
        if (i < tmpl->params.size()) {
            return tmpl->params[i].type.get();
        }
        return variadic && !call.spread ? tmpl->params.back().type.get() : nullptr;
    };
    const auto spread_at = [&](size_t i) { return call.spread && i + 1 == call.args.size(); };
    const auto bound_type = [&](size_t i, const Type* aty) {
        return spread_at(i) && variadic && aty->is_slice() ? aty->elem : aty;
    };

    AliasEnv root_env{tmpl_pkg_id, tmpl_imports, {}, &res, true};
    // Pass 1: check all non-closure arguments and unify their types
    for (size_t i = 0; i < call.args.size(); ++i) {
        if (pattern(i) == nullptr) continue;
        if (std::holds_alternative<FuncLitExpr>(call.args[i]->node)) {
            continue;
        }
        // An untyped `{...}` does not bind type parameters: it is checked against
        // the instantiated parameter type once the other arguments have fixed it.
        if (const auto* slit = std::get_if<StructLitExpr>(&call.args[i]->node);
            slit != nullptr && slit->type_name.empty()) {
            continue;
        }
        // An earlier argument may fix the type of a numeric literal here.
        const Type* hint = nullptr;
        if (const auto* name = std::get_if<NamedTypeExpr>(&pattern(i)->node);
            !spread_at(i) && name != nullptr && name->pkg_alias.empty() && name->type_args.empty()) {
            if (auto bound = out_bindings.find(name->name);
                bound != out_bindings.end() && bound->second != nullptr && bound->second->is_plain_numeric()) {
                hint = bound->second;
            }
        }
        const Type* aty = check_expr(call.args[i].get(), res, hint);
        if (!aty) return false;
        if (!unify_type_pattern(pattern(i), bound_type(i, aty), root_env, param_names, out_bindings)) {
            diag_.report_error(call_span, "conflicting inferred type arguments in generic call");
            return false;
        }
    }

    // Pass 2: fixpoint loop over closure arguments whose parameter types are ready
    bool progress = true;
    while (progress) {
        progress = false;
        for (size_t i = 0; i < call.args.size(); ++i) {
            if (pattern(i) == nullptr) continue;
            if (out_checked[i]) continue;
            const auto* lit = std::get_if<FuncLitExpr>(&call.args[i]->node);
            if (!lit) continue;

            ClosureHint ch = build_closure_hint(
                pattern(i), tmpl_pkg_id, tmpl_imports, param_names, out_bindings, res);
            bool ready = true;
            for (size_t j = 0; j < lit->params.size(); ++j) {
                if (lit->params[j].type == nullptr) {
                    if (!ch.has_param_hints || j >= ch.param_types.size() || ch.param_types[j] == nullptr) {
                        ready = false;
                        break;
                    }
                }
            }
            if (!ready) continue;

            const ClosureHint* ch_ptr = (ch.has_param_hints || ch.has_return_hint) ? &ch : nullptr;
            const Type* fn_ty = check_func_lit(*lit, call.args[i].get(), res, ch_ptr);
            res.expr_types[call.args[i].get()] = fn_ty;
            out_checked[i] = true;
            progress = true;
            if (!fn_ty) return false;
            if (!unify_type_pattern(pattern(i), fn_ty, root_env, param_names, out_bindings)) {
                diag_.report_error(call_span, "conflicting inferred type arguments in generic call");
                return false;
            }
        }
    }

    // Fallback: check any remaining closure arguments (emits clear untyped-param diagnostics)
    for (size_t i = 0; i < call.args.size(); ++i) {
        if (pattern(i) == nullptr) continue;
        if (out_checked[i]) continue;
        const auto* lit = std::get_if<FuncLitExpr>(&call.args[i]->node);
        if (!lit) continue;

        ClosureHint ch = build_closure_hint(
            pattern(i), tmpl_pkg_id, tmpl_imports, param_names, out_bindings, res);
        const ClosureHint* ch_ptr = (ch.has_param_hints || ch.has_return_hint) ? &ch : nullptr;
        const Type* fn_ty = check_func_lit(*lit, call.args[i].get(), res, ch_ptr);
        res.expr_types[call.args[i].get()] = fn_ty;
        out_checked[i] = true;
        if (!fn_ty || diag_.has_errors()) return false;
        if (!unify_type_pattern(pattern(i), fn_ty, root_env, param_names, out_bindings)) {
            diag_.report_error(call_span, "conflicting inferred type arguments in generic call");
            return false;
        }
    }

    out_ordered_args.clear();
    out_ordered_args.reserve(tmpl->type_params.size());
    for (const auto& tp : tmpl->type_params) {
        auto it = out_bindings.find(tp.name);
        if (it == out_bindings.end() || it->second == nullptr) {
            diag_.report_error(call_span, std::format("cannot infer type argument '{}' (specify '<...>' explicitly)", tp.name));
            return false;
        }
        out_ordered_args.push_back(it->second);
    }
    return true;
}

const Type* TypeChecker::check_generic_inst_expr(const GenericInstExpr& gi, const Expr* gi_expr,
                                                 SemaResult& res, bool for_call,
                                                 const FuncDecl** out_fn,
                                                 bool* out_is_method,
                                                 bool* out_auto_addr,
                                                 bool* out_auto_deref) {
    if (out_fn) *out_fn = nullptr;
    if (out_is_method) *out_is_method = false;
    if (out_auto_addr) *out_auto_addr = false;
    if (out_auto_deref) *out_auto_deref = false;

    std::vector<const Type*> targs;
    targs.reserve(gi.type_args.size());
    for (const auto& ta : gi.type_args) {
        const Type* ty = resolve_type_expr(ta.get(), res);
        if (!ty) return nullptr;
        targs.push_back(ty);
    }

    if (const auto* id = std::get_if<IdentExpr>(&gi.target->node)) {
        const PackageSema& cur = res.packages[current_pkg_id_];
        auto git = cur.generic_funcs.find(id->name);
        if (git == cur.generic_funcs.end()) {
            diag_.report_error(gi.target->span,
                               std::format("'{}' is not a generic function", id->name));
            return nullptr;
        }
        const FuncDecl* tmpl = git->second;
        if (targs.size() != tmpl->type_params.size()) {
            diag_.report_error(gi_expr->span,
                               std::format("generic function '{}' expects {} type argument(s), got {}",
                                           id->name, tmpl->type_params.size(), targs.size()));
            return nullptr;
        }
        if (!check_type_param_constraints(tmpl->type_params, targs, gi_expr->span, res)) {
            return nullptr;
        }
        std::unordered_map<std::string, const Type*> bindings;
        for (size_t i = 0; i < tmpl->type_params.size(); ++i) {
            bindings.emplace(tmpl->type_params[i].name, targs[i]);
        }
        const std::unordered_map<std::string, size_t>* f_imps = nullptr;
        if (auto iit = cur.decl_file_imports.find(tmpl); iit != cur.decl_file_imports.end()) {
            f_imps = iit->second;
        } else {
            f_imps = current_file_imports_;
        }
        const FuncDecl* inst = instantiate_generic_func(
            tmpl, current_pkg_id_, f_imps, std::move(bindings), targs, "", gi_expr->span, res);
        const FuncSig& sig = res.func_sigs.at(inst);
        if (out_fn) *out_fn = inst;
        if (!for_call) {
            if (sig.is_intrinsic) {
                diag_.report_error(gi_expr->span,
                                   std::format("cannot use compiler intrinsic '{}' as a value", id->name));
                return nullptr;
            }
            res.func_values[gi_expr] = inst;
            res.expr_types[gi_expr] = res.types.func_of(sig.params, sig.return_type, sig.is_variadic);
            return res.expr_types[gi_expr];
        }
        res.expr_types[gi_expr] = res.types.func_of(sig.params, sig.return_type, sig.is_variadic);
        return sig.return_type;
    }

    if (const auto* fe = std::get_if<FieldExpr>(&gi.target->node)) {
        if (const auto* pkg_id_expr = std::get_if<IdentExpr>(&fe->base->node)) {
            if (!lookup_var(pkg_id_expr->name).has_value()) {
                if (auto dep_id = lookup_import(pkg_id_expr->name)) {
                    const PackageSema& dep = res.packages[*dep_id];
                    auto git = dep.generic_funcs.find(fe->field);
                    if (git == dep.generic_funcs.end()) {
                        diag_.report_error(gi.target->span,
                                           std::format("package '{}' has no generic function '{}'",
                                                       pkg_id_expr->name, fe->field));
                        return nullptr;
                    }
                    const FuncDecl* tmpl = git->second;
                    if (!tmpl->is_public) {
                        diag_.report_error(gi.target->span,
                                           std::format("cannot access private generic function '{}.{}'",
                                                       pkg_id_expr->name, fe->field));
                        return nullptr;
                    }
                    if (targs.size() != tmpl->type_params.size()) {
                        diag_.report_error(gi_expr->span,
                                           std::format("generic function '{}.{}' expects {} type argument(s), got {}",
                                                       pkg_id_expr->name, fe->field,
                                                       tmpl->type_params.size(), targs.size()));
                        return nullptr;
                    }
                    if (!check_type_param_constraints(tmpl->type_params, targs, gi_expr->span, res)) {
                        return nullptr;
                    }
                    std::unordered_map<std::string, const Type*> bindings;
                    for (size_t i = 0; i < tmpl->type_params.size(); ++i) {
                        bindings.emplace(tmpl->type_params[i].name, targs[i]);
                    }
                    const std::unordered_map<std::string, size_t>* f_imps = nullptr;
                    if (auto iit = dep.decl_file_imports.find(tmpl); iit != dep.decl_file_imports.end()) {
                        f_imps = iit->second;
                    }
                    const FuncDecl* inst = instantiate_generic_func(
                        tmpl, *dep_id, f_imps, std::move(bindings), targs, "", gi_expr->span, res);
                    const FuncSig& sig = res.func_sigs.at(inst);
                    if (out_fn) *out_fn = inst;
                    if (!for_call) {
                        if (sig.is_intrinsic) {
                            diag_.report_error(gi_expr->span,
                                               std::format("cannot use compiler intrinsic '{}.{}' as a value",
                                                           pkg_id_expr->name, fe->field));
                            return nullptr;
                        }
                        res.func_values[gi_expr] = inst;
                        res.expr_types[gi_expr] = res.types.func_of(sig.params, sig.return_type, sig.is_variadic);
                        return res.expr_types[gi_expr];
                    }
                    res.expr_types[gi_expr] = res.types.func_of(sig.params, sig.return_type, sig.is_variadic);
                    return sig.return_type;
                }
            }
        }

        // Generic method on struct or enum: recv.method<T...>(...)
        const Type* recv_ty = check_expr(fe->base.get(), res);
        if (!recv_ty) return nullptr;
        const Type* base_ty = recv_ty->is_pointer() ? recv_ty->elem : recv_ty;
        if (!base_ty || !base_ty->can_have_methods()) {
            diag_.report_error(fe->base->span, std::format("type '{}' has no methods", recv_ty->name));
            return nullptr;
        }
        const std::string_view kind_word = base_ty->is_enum() ? "enum" : "struct";
        const size_t owner_pkg_id = base_ty->type_owner_pkg_id();
        auto gmit = generic_methods_.find(std::make_pair(base_ty, fe->field));
        if (gmit == generic_methods_.end()) {
            diag_.report_error(gi.target->span,
                               std::format("{} '{}' has no generic method '{}'", kind_word, base_ty->name, fe->field));
            return nullptr;
        }
        const GenericMethodTemplate& gm = gmit->second;
        const FuncDecl* tmpl = gm.decl;
        if (owner_pkg_id != current_pkg_id_ && !tmpl->is_public) {
            diag_.report_error(gi.target->span,
                               std::format("cannot access private generic method '{}' on {} '{}'",
                                           fe->field, kind_word, base_ty->name));
        }
        if (targs.size() != tmpl->type_params.size()) {
            diag_.report_error(gi_expr->span,
                               std::format("generic method '{}' expects {} type argument(s), got {}",
                                           fe->field, tmpl->type_params.size(), targs.size()));
            return nullptr;
        }
        if (!check_type_param_constraints(tmpl->type_params, targs, gi_expr->span, res)) {
            return nullptr;
        }
        std::unordered_map<std::string, const Type*> bindings = gm.receiver_bindings;
        for (size_t i = 0; i < tmpl->type_params.size(); ++i) {
            bindings[tmpl->type_params[i].name] = targs[i];
        }
        const std::unordered_map<std::string, size_t>* f_imps = nullptr;
        const PackageSema& owner_pkg = res.packages[gm.pkg_id];
        if (auto iit = owner_pkg.decl_file_imports.find(tmpl); iit != owner_pkg.decl_file_imports.end()) {
            f_imps = iit->second;
        } else if (gm.pkg_id == current_pkg_id_) {
            f_imps = current_file_imports_;
        }
        const FuncDecl* inst = instantiate_generic_func(
            tmpl, gm.pkg_id, f_imps, std::move(bindings), method_cache_args(*base_ty, targs),
            base_ty->name, gi_expr->span, res);
        const FuncSig& sig = res.func_sigs.at(inst);
        // An unresolvable receiver (e.g. its struct name was redeclared) was already reported.
        if (!sig.receiver_type) return nullptr;

        bool auto_addr = false;
        bool auto_deref = false;
        if (sig.receiver_type->is_pointer() && !recv_ty->is_pointer()) {
            if (!is_addressable(fe->base.get(), res)) {
                diag_.report_error(fe->base->span,
                                   std::format("cannot call pointer method '{}' on non-addressable value", fe->field));
                return nullptr;
            }
            auto_addr = true;
            note_address_taken(fe->base.get(), res);
        } else if (!sig.receiver_type->is_pointer() && recv_ty->is_pointer()) {
            auto_deref = true;
        }
        if (out_fn) *out_fn = inst;
        if (out_is_method) *out_is_method = true;
        if (out_auto_addr) *out_auto_addr = auto_addr;
        if (out_auto_deref) *out_auto_deref = auto_deref;
        if (!for_call) {
            res.bound_methods[fe] = BoundMethodInfo{inst, auto_addr, auto_deref};
            res.expr_types[gi_expr] = res.types.func_of(sig.params, sig.return_type, sig.is_variadic);
            return res.expr_types[gi_expr];
        }
        res.expr_types[gi_expr] = res.types.func_of(sig.params, sig.return_type, sig.is_variadic);
        return sig.return_type;
    }

    diag_.report_error(gi_expr->span, "expression cannot be instantiated with generic type arguments");
    return nullptr;
}

} // namespace baf_lang
