#include "sema/typechecker_internal.hpp"
#include "ast/ast_clone.hpp"

#include <algorithm>
#include <format>
#include <limits>
#include <set>
#include <tuple>
#include <unordered_set>
#include <utility>

namespace baf_lang {

using sema_detail::ContextGuard;
using sema_detail::extract_generic_receiver;
using sema_detail::validate_func_params_and_intrinsic;
using sema_detail::validate_interface_method_param;

namespace {

std::string sanitize_mangle_part(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '_') {
            out.push_back(c);
        } else if (c == '*') {
            out += "ptr_";
        } else if (c == '[' || c == ']') {
            out += "_";
        } else if (c == '<' || c == '>' || c == '(' || c == ')' || c == ',' || c == ' ' || c == '.') {
            if (out.empty() || out.back() != '_') out.push_back('_');
        } else {
            out.push_back('_');
        }
    }
    while (!out.empty() && out.back() == '_') out.pop_back();
    return out.empty() ? std::string("t") : out;
}

std::string format_generic_name(std::string_view base, const std::vector<const Type*>& args) {
    std::string out(base);
    out.push_back('<');
    for (size_t i = 0; i < args.size(); ++i) {
        if (i > 0) out += ", ";
        out += args[i] ? args[i]->name : "<err>";
    }
    out.push_back('>');
    return out;
}

} // namespace

bool TypeChecker::check_type_param_constraints(size_t pkg_id, const void* decl,
                                               const std::vector<TypeParam>& params,
                                               const std::vector<const Type*>& args,
                                               SourceSpan span, SemaResult& res) {
    const PackageSema& pkg = res.packages[pkg_id];
    const std::unordered_map<std::string, size_t>* imports = pkg_id == current_pkg_id_ ? current_file_imports_ : nullptr;
    if (auto it = pkg.decl_file_imports.find(decl); it != pkg.decl_file_imports.end()) imports = it->second;
    sema_detail::ContextGuard guard(current_pkg_id_, pkg_id, current_file_imports_, imports, type_param_scopes_);
    std::unordered_map<std::string, const Type*> tp_bindings;
    for (size_t i = 0; i < params.size() && i < args.size(); ++i) {
        if (args[i] != nullptr) {
            tp_bindings.emplace(params[i].name, args[i]);
        }
    }
    type_param_scopes_.push_back(std::move(tp_bindings));

    for (size_t i = 0; i < params.size() && i < args.size(); ++i) {
        const Type* arg = args[i];
        if (!arg) return false;
        if (arg->is_tuple() || arg->is_nil()) {
            diag_.report_error(span, std::format("invalid type argument '{}' for type parameter '{}'",
                                                 arg->name, params[i].name));
            return false;
        }
        if (params[i].constraint) {
            if (const auto* nte = std::get_if<NamedTypeExpr>(&params[i].constraint->node)) {
                if (nte->pkg_alias.empty() && nte->type_args.empty()) {
                    if (nte->name == "comparable") {
                        if (!arg->is_comparable()) {
                            diag_.report_error(span,
                                               std::format("type '{}' does not satisfy 'comparable' constraint for '{}'",
                                                           arg->name, params[i].name));
                            return false;
                        }
                        continue;
                    }
                    if (nte->name == "any") {
                        continue;
                    }
                }
            }
            const Type* cty = nullptr;
            {
                const std::string_view file = declaration_file(decl);
                DiagnosticEngine::FileScope file_scope(diag_, file.empty() ? diag_.file() : file);
                cty = resolve_type_expr(params[i].constraint.get(), res);
                if (!cty) return false;
                if (cty->is_any()) continue;
                if (!cty->is_interface()) {
                    diag_.report_error(params[i].constraint->span,
                                       std::format("invalid type constraint '{}'", cty->name));
                    return false;
                }
            }
            std::string reason;
            if (!satisfies_interface(arg, cty, res, &reason)) {
                diag_.report_error(span, reason.empty()
                                             ? std::format("type '{}' does not implement interface '{}'",
                                                           arg->name, cty->name)
                                             : reason);
                return false;
            }
        }
    }
    return true;
}

const Type* TypeChecker::instantiate_generic_struct(size_t pkg_id, const std::string& name,
                                                      const std::vector<const Type*>& type_args,
                                                      SourceSpan span, SemaResult& res) {
    const PackageSema& pkg_sema = res.packages[pkg_id];
    auto tmpl_it = pkg_sema.generic_structs.find(name);
    if (tmpl_it == pkg_sema.generic_structs.end()) {
        return nullptr;
    }
    const StructDecl* tmpl = tmpl_it->second;
    if (type_args.size() != tmpl->type_params.size()) {
        diag_.report_error(span, std::format("generic struct '{}' expects {} type argument(s), got {}",
                                             name, tmpl->type_params.size(), type_args.size()));
        return nullptr;
    }
    if (!check_type_param_constraints(pkg_id, tmpl, tmpl->type_params, type_args, span, res)) {
        return nullptr;
    }

    auto key = std::make_tuple(pkg_id, name, type_args);
    if (auto cit = mono_struct_cache_.find(key); cit != mono_struct_cache_.end()) {
        return cit->second;
    }

    const bool is_unsafe_ptr = pkg_sema.std_package_path == "unsafe" && name == "Ptr";
    if (is_unsafe_ptr && type_args[0]->is_void()) {
        const SourceSite site = unsafe_use_site_.value_or(SourceSite{span, diag_.file()});
        DiagnosticEngine::FileScope file_scope(diag_, site.file);
        diag_.report_error(site.span, "'unsafe.Ptr' cannot point to 'void'");
        return nullptr;
    }

    std::string inst_name = format_generic_name(name, type_args);
    Type* concrete = res.types.make_struct(pkg_id, inst_name, tmpl->is_public, tmpl->is_attr);
    concrete->struct_info->generic_template_pkg = pkg_id;
    concrete->struct_info->generic_template_name = name;
    concrete->struct_info->generic_type_args = type_args;

    mono_struct_cache_.emplace(std::move(key), concrete);
    res.mono_structs.push_back(MonoStructEntry{pkg_id, concrete});
    if (is_unsafe_ptr) {
        untraced_checks_.push_back(UntracedCheck{
            type_args[0],
            std::format("'unsafe.Ptr' cannot point to '{}', which contains garbage-collected references",
                        type_args[0]->name),
            unsafe_use_site_.value_or(SourceSite{span, diag_.file()})});
    }

    const std::unordered_map<std::string, size_t>* tmpl_imports = nullptr;
    if (auto iit = pkg_sema.decl_file_imports.find(tmpl); iit != pkg_sema.decl_file_imports.end()) {
        tmpl_imports = iit->second;
    }

    {
        DiagnosticEngine::FileScope file_scope(diag_, declaration_file(tmpl));
        ContextGuard guard(current_pkg_id_, pkg_id, current_file_imports_, tmpl_imports, type_param_scopes_);
        std::unordered_map<std::string, const Type*> bindings;
        for (size_t i = 0; i < tmpl->type_params.size(); ++i) {
            bindings.emplace(tmpl->type_params[i].name, type_args[i]);
        }
        type_param_scopes_.push_back(bindings);
        // Array lengths name constants of the template's package, not of the place it is used.
        PackageScopeGuard scope_guard(*this, pkg_id, res);

        StructInfo* info = concrete->struct_info;
        for (const auto& f : tmpl->fields) {
            if (info->field_map.contains(f.name)) {
                diag_.report_error(f.span, std::format("duplicate field '{}' in struct '{}'", f.name, name));
                continue;
            }
            const Type* fty = resolve_type_expr(f.type.get(), res);
            if (!fty) continue;
            if (fty->is_void()) {
                diag_.report_error(f.span, "struct field cannot have type 'void'");
                continue;
            }
            if (fty->is_tuple()) {
                diag_.report_error(f.span, "struct field cannot have tuple type");
                continue;
            }
            if (tmpl->is_attr && !is_valid_attr_field_type(fty)) {
                diag_.report_error(f.span, std::format("attribute struct field '{}' cannot have non-constant type '{}'",
                                                       f.name, fty->name));
                continue;
            }
            size_t idx = info->fields.size();
            info->field_map.emplace(f.name, idx);
            info->fields.push_back(StructFieldInfo{f.name, fty, f.is_public, idx, {}});
        }
        mark_packed_struct(*tmpl, *info, res);
        add_instance_attrs({.struct_decl = tmpl, .type = concrete, .pkg_id = pkg_id, .file_imports = tmpl_imports,
                            .type_bindings = std::move(bindings)}, res);
    }

    // Check value-recursion cycle starting from this instantiated struct
    {
        std::unordered_set<const StructInfo*> visiting;
        std::unordered_set<const StructInfo*> visited;
        auto check_val_cycle = [&](auto& self, const StructInfo* s) -> bool {
            if (visiting.contains(s)) {
                diag_.report_error(span, std::format("invalid recursive struct '{}'", s->name));
                return false;
            }
            if (visited.contains(s)) return true;
            visiting.insert(s);
            for (const auto& sf : s->fields) {
                const Type* type = sf.type;
                while (type && type->is_array()) type = type->elem;
                if (type && type->is_struct()) {
                    if (!self(self, type->struct_info)) return false;
                }
            }
            visiting.erase(s);
            visited.insert(s);
            return true;
        };
        check_val_cycle(check_val_cycle, concrete->struct_info);
    }

    // Instantiate or register methods declared on this generic struct
    auto mit = pkg_sema.generic_struct_methods.find(name);
    if (mit != pkg_sema.generic_struct_methods.end()) {
        for (const FuncDecl* m : mit->second) {
            if (concrete->struct_info->field_map.contains(m->name)) {
                diag_.report_error(m->span, std::format("method '{}' conflicts with field of struct '{}'",
                                                         m->name, name));
                continue;
            }
            std::string recv_st_name;
            std::vector<std::string> recv_param_names;
            bool recv_is_ptr = false;
            extract_generic_receiver(*m->receiver, recv_st_name, recv_param_names, recv_is_ptr);
            std::unordered_map<std::string, const Type*> recv_bindings;
            for (size_t i = 0; i < recv_param_names.size() && i < type_args.size(); ++i) {
                recv_bindings.emplace(recv_param_names[i], type_args[i]);
            }
            const std::unordered_map<std::string, size_t>* m_imports = nullptr;
            if (auto miit = pkg_sema.decl_file_imports.find(m); miit != pkg_sema.decl_file_imports.end()) {
                m_imports = miit->second;
            }
            if (m->type_params.empty()) {
                if (concrete->struct_info->methods.contains(m->name)) {
                    diag_.report_error(m->span, std::format("duplicate method '{}' on struct '{}'",
                                                             m->name, name));
                    continue;
                }
                const FuncDecl* inst_m = instantiate_generic_func(
                    m, pkg_id, m_imports, std::move(recv_bindings), type_args,
                    concrete->struct_info->name, span, res);
                concrete->struct_info->methods.emplace(m->name, inst_m);
            } else {
                auto key_gm = std::make_pair(static_cast<const Type*>(concrete), m->name);
                if (generic_methods_.contains(key_gm) || concrete->struct_info->methods.contains(m->name)) {
                    diag_.report_error(m->span, std::format("duplicate method '{}' on struct '{}'",
                                                             m->name, name));
                    continue;
                }
                generic_methods_.emplace(std::move(key_gm),
                                         GenericMethodTemplate{m, pkg_id, std::move(recv_bindings)});
            }
        }
    }

    return concrete;
}

const Type* TypeChecker::instantiate_generic_interface(size_t pkg_id, const std::string& name,
                                                         const std::vector<const Type*>& type_args,
                                                         SourceSpan span, SemaResult& res) {
    const PackageSema& pkg_sema = res.packages[pkg_id];
    auto tmpl_it = pkg_sema.generic_interfaces.find(name);
    if (tmpl_it == pkg_sema.generic_interfaces.end()) {
        return nullptr;
    }
    const InterfaceDecl* tmpl = tmpl_it->second;
    if (type_args.size() != tmpl->type_params.size()) {
        diag_.report_error(span, std::format("generic interface '{}' expects {} type argument(s), got {}",
                                             name, tmpl->type_params.size(), type_args.size()));
        return nullptr;
    }
    if (!check_type_param_constraints(pkg_id, tmpl, tmpl->type_params, type_args, span, res)) {
        return nullptr;
    }

    auto key = std::make_tuple(pkg_id, name, type_args);
    if (auto cit = mono_iface_cache_.find(key); cit != mono_iface_cache_.end()) {
        return cit->second;
    }

    std::string inst_name = format_generic_name(name, type_args);
    Type* concrete = res.types.make_interface(pkg_id, inst_name, tmpl->is_public);
    concrete->interface_info->generic_template_pkg = pkg_id;
    concrete->interface_info->generic_template_name = name;
    concrete->interface_info->generic_type_args = type_args;

    mono_iface_cache_.emplace(std::move(key), concrete);

    const std::unordered_map<std::string, size_t>* tmpl_imports = nullptr;
    if (auto iit = pkg_sema.decl_file_imports.find(tmpl); iit != pkg_sema.decl_file_imports.end()) {
        tmpl_imports = iit->second;
    }

    {
        DiagnosticEngine::FileScope file_scope(diag_, declaration_file(tmpl));
        ContextGuard guard(current_pkg_id_, pkg_id, current_file_imports_, tmpl_imports, type_param_scopes_);
        std::unordered_map<std::string, const Type*> bindings;
        for (size_t i = 0; i < tmpl->type_params.size(); ++i) {
            bindings.emplace(tmpl->type_params[i].name, type_args[i]);
        }
        type_param_scopes_.push_back(std::move(bindings));

        InterfaceInfo* info = concrete->interface_info;
        for (const auto& m : tmpl->methods) {
            if (info->method_map.contains(m.name)) {
                diag_.report_error(m.span, std::format("duplicate method '{}' in interface '{}'", m.name, name));
                continue;
            }
            InterfaceMethodSig msig;
            msig.name = m.name;
            for (const auto& p : m.params) {
                const Type* pty = resolve_param_type(p, res);
                validate_interface_method_param(diag_, p, pty);
                msig.params.push_back(pty);
                msig.is_variadic = msig.is_variadic || p.is_variadic;
            }
            msig.return_type = m.return_type ? resolve_type_expr(m.return_type.get(), res) : res.types.void_t();
            size_t idx = info->methods.size();
            info->method_map.emplace(m.name, idx);
            info->methods.push_back(std::move(msig));
        }
    }

    return concrete;
}

const Type* TypeChecker::resolve_type_alias(size_t pkg_id, const TypeAliasDecl* decl,
                                            SourceSpan use_span, SemaResult& res) {
    if (decl == nullptr) return nullptr;
    if (auto it = resolved_type_aliases_.find(decl); it != resolved_type_aliases_.end()) {
        return it->second;
    }
    if (resolving_type_aliases_.contains(decl)) {
        diag_.report_error(use_span, std::format("cyclic type alias '{}'", decl->name));
        return nullptr;
    }
    constexpr int max_alias_depth = 64;
    if (alias_depth_ >= max_alias_depth) {
        diag_.report_error(use_span, std::format("type alias expansion depth exceeded for '{}'", decl->name));
        return nullptr;
    }
    resolving_type_aliases_.insert(decl);
    ++alias_depth_;
    const PackageSema& pkg_sema = res.packages[pkg_id];
    const std::unordered_map<std::string, size_t>* tmpl_imports = nullptr;
    if (auto iit = pkg_sema.decl_file_imports.find(decl); iit != pkg_sema.decl_file_imports.end()) {
        tmpl_imports = iit->second;
    }
    const Type* resolved = nullptr;
    {
        DiagnosticEngine::FileScope file_scope(diag_, declaration_file(decl));
        ContextGuard guard(current_pkg_id_, pkg_id, current_file_imports_, tmpl_imports, type_param_scopes_);
        PackageScopeGuard scope_guard(*this, pkg_id, res);
        resolved = resolve_type_expr(decl->target.get(), res);
    }
    --alias_depth_;
    resolving_type_aliases_.erase(decl);
    resolved_type_aliases_[decl] = resolved;
    return resolved;
}

const Type* TypeChecker::instantiate_generic_alias(size_t pkg_id, const std::string& name,
                                                   const std::vector<const Type*>& type_args,
                                                   SourceSpan span, SemaResult& res) {
    const PackageSema& pkg_sema = res.packages[pkg_id];
    auto tmpl_it = pkg_sema.generic_type_aliases.find(name);
    if (tmpl_it == pkg_sema.generic_type_aliases.end()) {
        return nullptr;
    }
    const TypeAliasDecl* tmpl = tmpl_it->second;
    if (type_args.size() != tmpl->type_params.size()) {
        diag_.report_error(span, std::format("generic type alias '{}' expects {} type argument(s), got {}",
                                             name, tmpl->type_params.size(), type_args.size()));
        return nullptr;
    }
    if (!check_type_param_constraints(pkg_id, tmpl, tmpl->type_params, type_args, span, res)) {
        return nullptr;
    }
    auto key = std::make_tuple(pkg_id, name, type_args);
    if (auto cit = mono_alias_cache_.find(key); cit != mono_alias_cache_.end()) {
        return cit->second;
    }
    if (resolving_mono_aliases_.contains(key)) {
        diag_.report_error(span, std::format("cyclic type alias '{}'", name));
        return nullptr;
    }
    constexpr int max_alias_depth = 64;
    if (alias_depth_ >= max_alias_depth) {
        diag_.report_error(span, std::format("type alias expansion depth exceeded for '{}'", name));
        return nullptr;
    }
    resolving_mono_aliases_.insert(key);
    ++alias_depth_;
    const std::unordered_map<std::string, size_t>* tmpl_imports = nullptr;
    if (auto iit = pkg_sema.decl_file_imports.find(tmpl); iit != pkg_sema.decl_file_imports.end()) {
        tmpl_imports = iit->second;
    }
    const Type* resolved = nullptr;
    {
        DiagnosticEngine::FileScope file_scope(diag_, declaration_file(tmpl));
        ContextGuard guard(current_pkg_id_, pkg_id, current_file_imports_, tmpl_imports, type_param_scopes_);
        std::unordered_map<std::string, const Type*> bindings;
        for (size_t i = 0; i < tmpl->type_params.size(); ++i) {
            bindings.emplace(tmpl->type_params[i].name, type_args[i]);
        }
        type_param_scopes_.push_back(std::move(bindings));
        PackageScopeGuard scope_guard(*this, pkg_id, res);
        resolved = resolve_type_expr(tmpl->target.get(), res);
    }
    --alias_depth_;
    resolving_mono_aliases_.erase(key);
    mono_alias_cache_.emplace(std::move(key), resolved);
    return resolved;
}

const FuncDecl* TypeChecker::instantiate_generic_func(
    const FuncDecl* tmpl, size_t pkg_id,
    const std::unordered_map<std::string, size_t>* file_imports,
    std::unordered_map<std::string, const Type*> bindings,
    const std::vector<const Type*>& cache_key_args,
    const std::string& owner_struct_name,
    SourceSpan span, SemaResult& res) {
    auto key = std::make_pair(tmpl, cache_key_args);
    if (auto it = mono_func_cache_.find(key); it != mono_func_cache_.end()) {
        return it->second;
    }

    auto cloned_up = clone_func_decl(*tmpl);
    const FuncDecl* cloned = cloned_up.get();
    res.mono_funcs.push_back(MonoFuncEntry{pkg_id, std::move(cloned_up)});
    mono_func_cache_.emplace(std::move(key), cloned);

    std::string mangled;
    if (!owner_struct_name.empty()) {
        mangled = std::format("baf_mono_p{}_{}_{}_{}", pkg_id,
                              sanitize_mangle_part(owner_struct_name),
                              sanitize_mangle_part(tmpl->name), mono_counter_++);
    } else {
        mangled = std::format("baf_mono_p{}_{}_{}", pkg_id,
                              sanitize_mangle_part(tmpl->name), mono_counter_++);
    }
    res.mono_mangled_names.emplace(cloned, std::move(mangled));

    const auto outer_use_site = unsafe_use_site_;
    if (current_pkg_id_ != pkg_id && res.packages[pkg_id].std_package_path == "unsafe") {
        unsafe_use_site_ = SourceSite{span, diag_.file()};
        if (tmpl->is_intrinsic && std::ranges::any_of(cache_key_args, [](const Type* t) { return t->is_void(); })) {
            diag_.report_error(span, std::format("type argument of 'unsafe.{}' cannot be 'void'", tmpl->name));
        } else if (tmpl->is_intrinsic && tmpl->name == "bit_cast" && cache_key_args.size() == 2) {
            bit_cast_checks_.push_back(BitCastCheck{cache_key_args[0], cache_key_args[1], *unsafe_use_site_});
        }
    }
    {
        DiagnosticEngine::FileScope file_scope(diag_, declaration_file(tmpl));
        ContextGuard guard(current_pkg_id_, pkg_id, current_file_imports_, file_imports, type_param_scopes_);
        type_param_scopes_.push_back(bindings);

        FuncSig sig;
        sig.pkg_id = pkg_id;
        sig.decl = cloned;
        sig.name = cloned->name;
        sig.is_public = cloned->is_public;
        sig.is_extern = cloned->is_extern;
        sig.type_args = cache_key_args;
        if (cloned->receiver.has_value()) {
            sig.receiver_type = resolve_type_expr(cloned->receiver->type.get(), res);
        }
        for (const auto& p : cloned->params) {
            sig.params.push_back(resolve_param_type(p, res));
        }
        sig.return_type = cloned->return_type ? resolve_type_expr(cloned->return_type.get(), res)
                                              : res.types.void_t();
        validate_func_params_and_intrinsic(diag_, res.packages[pkg_id], *cloned, sig);
        res.func_sigs.emplace(cloned, std::move(sig));
        check_func_hints(*cloned, res);
    }
    unsafe_use_site_ = outer_use_site;

    if (tmpl->is_attr) {
        // Checked now, because an attribute may be about to call it.
        check_apart(pkg_id, declaration_file(tmpl), file_imports, std::move(bindings), res,
                    [&] { check_attr_func(*cloned, res); });
        return cloned;
    }
    mono_worklist_.push_back(MonoWorkItem{cloned, pkg_id, file_imports, std::move(bindings), declaration_file(tmpl)});
    return cloned;
}

std::vector<const Type*> sema_detail::method_cache_args(const Type& receiver,
                                                        const std::vector<const Type*>& method_args) {
    std::vector<const Type*> args = receiver.type_generic_args();
    args.insert(args.end(), method_args.begin(), method_args.end());
    return args;
}

bool sema_detail::contains_traced_refs(const Type* ty) {
    return traced_ref_count(ty) != 0;
}

bool sema_detail::has_traced_array(const Type* ty) {
    if (ty->is_array()) {
        return contains_traced_refs(ty);
    }
    if (ty->is_struct()) {
        for (const auto& field : ty->struct_info->fields) {
            if (has_traced_array(field.type)) return true;
        }
    }
    return false;
}

uint64_t sema_detail::traced_ref_count(const Type* ty) {
    constexpr uint64_t kSaturated = std::numeric_limits<uint64_t>::max();
    if (ty->is_array()) {
        const uint64_t per_elem = ty->array_len == 0 ? 0 : traced_ref_count(ty->elem);
        if (per_elem != 0 && ty->array_len > kSaturated / per_elem) return kSaturated;
        return per_elem * ty->array_len;
    }
    if (ty->is_struct()) {
        uint64_t total = 0;
        for (const auto& field : ty->struct_info->fields) {
            const uint64_t n = traced_ref_count(field.type);
            total = n > kSaturated - total ? kSaturated : total + n;
        }
        return total;
    }
    return ty->is_bool() || ty->is_numeric() ? 0 : 1;
}

void TypeChecker::apply_packed_attr(const Type* type, SourceSpan span, const SemaResult& res) {
    for (const AttrInstance& attr : type->struct_info->attrs) {
        const StructInfo& info = *attr.type->struct_info;
        if (res.packages[info.owner_pkg_id].std_package_path != "unsafe" || info.name != "Packed") continue;
        type->struct_info->is_packed = true;
        untraced_checks_.push_back(UntracedCheck{
            type,
            std::format("'@unsafe.Packed' struct '{}' cannot contain garbage-collected references", type->name),
            SourceSite{span, diag_.file()}});
    }
}

// Sets the packing of concrete structs ahead of the full attribute check, which
// needs the values of package constants.
void TypeChecker::mark_packed_structs(const File& file, SemaResult& res) {
    for (const auto& decl : file.decls) {
        const auto* st = std::get_if<StructDecl>(&decl.node);
        auto info = st != nullptr ? struct_decl_infos_.find(st) : struct_decl_infos_.end();
        if (info == struct_decl_infos_.end()) continue;
        mark_packed_struct(*st, *info->second, res);
    }
}

void TypeChecker::mark_packed_struct(const StructDecl& decl, StructInfo& info, const SemaResult& res) {
    info.is_vector = decl.name == "V128" && res.packages[info.owner_pkg_id].std_package_path == "simd";
    for (const AttrSpec& spec : decl.attrs) {
        const auto* lit = std::get_if<StructLitExpr>(&spec.value->node);
        if (lit == nullptr || lit->type_name != "Packed") continue;
        const auto pkg_id = lit->pkg_alias.empty() ? std::optional(current_pkg_id_) : lookup_import(lit->pkg_alias);
        if (pkg_id && res.packages[*pkg_id].std_package_path == "unsafe") {
            info.is_packed = true;
        }
    }
}

void TypeChecker::check_untraced_types() {
    // A type written once is resolved again for every instance of a generic.
    std::set<std::tuple<std::string_view, uint32_t, std::string>> reported;
    for (UntracedCheck& check : untraced_checks_) {
        if (sema_detail::traced_ref_count(check.type) > check.max_refs &&
            reported.emplace(check.site.file, check.site.span.start.offset, check.message).second) {
            DiagnosticEngine::FileScope file_scope(diag_, check.site.file);
            diag_.report_error(check.site.span, std::move(check.message));
        }
    }
    untraced_checks_.clear();
    for (const BitCastCheck& check : bit_cast_checks_) {
        DiagnosticEngine::FileScope file_scope(diag_, check.site.file);
        for (const Type* type : {check.to, check.from}) {
            if (sema_detail::contains_traced_refs(type)) {
                diag_.report_error(check.site.span,
                                   std::format("'unsafe.bit_cast' cannot convert '{}', which contains "
                                               "garbage-collected references", type->name));
            }
        }
        const uint64_t to_size = sema_detail::layout_of(check.to).size;
        const uint64_t from_size = sema_detail::layout_of(check.from).size;
        if (to_size != from_size) {
            diag_.report_error(check.site.span,
                               std::format("'unsafe.bit_cast' needs types of the same size, but '{}' has {} "
                                           "bytes and '{}' has {}", check.from->name, from_size,
                                           check.to->name, to_size));
        }
    }
    bit_cast_checks_.clear();
}

void TypeChecker::instantiate_map_funcs(const Type* map, SemaResult& res) {
    // The editor does not load this package.
    const auto runtime = std::ranges::find(res.packages, "runtime", &PackageSema::std_package_path);
    if (runtime == res.packages.end() || diag_.has_errors()) return;

    MapFuncs funcs;
    const std::pair<const char*, const FuncDecl**> names[] = {
        {"map_make", &funcs.make}, {"map_len", &funcs.len},       {"map_find", &funcs.find}, {"map_slot", &funcs.slot},
        {"map_set", &funcs.set},   {"map_remove", &funcs.remove}, {"map_next", &funcs.next}, {"map_entry", &funcs.entry},
        {"map_grow", &funcs.grow},   {"map_shrink", &funcs.shrink}, {"map_init", &funcs.init},
    };
    for (const auto& [name, func] : names) {
        const auto it = runtime->generic_funcs.find(name);
        if (it == runtime->generic_funcs.end() || it->second->type_params.size() != 2) {
            diag_.report_error(SourceSpan{}, std::format("std/runtime does not define '{}<K, V>'", name));
            return;
        }
        const FuncDecl* tmpl = it->second;
        const auto imports = runtime->decl_file_imports.find(tmpl);
        *func = instantiate_generic_func(
            tmpl, runtime->id, imports != runtime->decl_file_imports.end() ? imports->second : nullptr,
            {{tmpl->type_params[0].name, map->key}, {tmpl->type_params[1].name, map->val}},
            {map->key, map->val}, "", tmpl->span, res);
    }
    res.map_funcs.emplace(map, funcs);
}

void TypeChecker::drain_mono_worklist(SemaResult& res) {
    size_t idx = 0;
    size_t next_map = 0;
    while (true) {
        if (idx == mono_worklist_.size()) {
            if (next_map == res.types.map_types().size()) break;
            instantiate_map_funcs(res.types.map_types()[next_map++], res);
            continue;
        }
        MonoWorkItem item = std::move(mono_worklist_[idx++]);
        if (item.decl->is_extern || item.decl->is_intrinsic) continue;

        PackageScopeGuard scope_guard(*this, item.pkg_id, res);
        DiagnosticEngine::FileScope file_scope(diag_, item.file);
        ContextGuard guard(current_pkg_id_, item.pkg_id, current_file_imports_,
                           item.file_imports, type_param_scopes_);
        type_param_scopes_.push_back(std::move(item.type_bindings));
        if (!func_states_.contains(item.decl)) check_function(*item.decl, res);
        check_runtime_mode(*item.decl, res);
    }
    mono_worklist_.clear();
}

} // namespace baf_lang
