#include "sema/typechecker_internal.hpp"

#include <algorithm>
#include <format>
#include <type_traits>
#include <unordered_set>
#include <utility>

namespace baf_lang {

namespace sema_detail {

bool extract_generic_receiver(const Receiver& rec, std::string& out_struct_name,
                              std::vector<std::string>& out_param_names, bool& out_is_ptr) {
    out_is_ptr = false;
    out_param_names.clear();
    const TypeExpr* te = rec.type.get();
    if (!te) return false;
    if (const auto* pt = std::get_if<PointerTypeExpr>(&te->node)) {
        out_is_ptr = true;
        te = pt->elem.get();
    }
    if (!te) return false;
    if (const auto* nte = std::get_if<NamedTypeExpr>(&te->node)) {
        if (nte->pkg_alias.empty() && !nte->type_args.empty()) {
            out_struct_name = nte->name;
            for (const auto& ta : nte->type_args) {
                if (const auto* tp = ta ? std::get_if<NamedTypeExpr>(&ta->node) : nullptr) {
                    if (tp->pkg_alias.empty() && tp->type_args.empty()) {
                        out_param_names.push_back(tp->name);
                        continue;
                    }
                }
                out_param_names.clear();
                return false;
            }
            return true;
        }
    }
    return false;
}

void validate_interface_method_param(DiagnosticEngine& diag, const Param& p, const Type* pty) {
    if (pty && pty->is_void()) {
        diag.report_error(p.span, "parameter cannot have type 'void'");
    }
}

} // namespace sema_detail

using sema_detail::extract_generic_receiver;
using sema_detail::classify_intrinsic;
using sema_detail::validate_func_params_and_intrinsic;
using sema_detail::validate_interface_method_param;

namespace {

// Reports whether e can be a constant whose value is known before any type is declared.
bool is_early_const_expr(const Expr* e, const TypeRegistry& types) {
    if (e == nullptr) return false;
    return std::visit([&](const auto& node) -> bool {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, IntLitExpr> || std::is_same_v<T, FloatLitExpr> ||
                      std::is_same_v<T, BoolLitExpr> || std::is_same_v<T, StringLitExpr> ||
                      std::is_same_v<T, IdentExpr>) {
            return true;
        } else if constexpr (std::is_same_v<T, FieldExpr>) {
            return std::holds_alternative<IdentExpr>(node.base->node);
        } else if constexpr (std::is_same_v<T, UnaryExpr>) {
            return is_early_const_expr(node.operand.get(), types);
        } else if constexpr (std::is_same_v<T, BinaryExpr>) {
            return is_early_const_expr(node.lhs.get(), types) && is_early_const_expr(node.rhs.get(), types);
        } else if constexpr (std::is_same_v<T, CallExpr>) {
            const auto* id = std::get_if<IdentExpr>(&node.callee->node);
            const Type* target = id ? types.lookup_builtin(id->name) : nullptr;
            return target != nullptr && target->is_plain_numeric() && node.args.size() == 1 &&
                   is_early_const_expr(node.args[0].get(), types);
        } else {
            return false;
        }
    }, e->node);
}

// Collects the names e uses from its own package, which must be known before e is evaluated.
void collect_local_names(const Expr* e, std::vector<std::string>& names) {
    std::visit([&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, IdentExpr>) {
            names.push_back(node.name);
        } else if constexpr (std::is_same_v<T, UnaryExpr>) {
            collect_local_names(node.operand.get(), names);
        } else if constexpr (std::is_same_v<T, BinaryExpr>) {
            collect_local_names(node.lhs.get(), names);
            collect_local_names(node.rhs.get(), names);
        } else if constexpr (std::is_same_v<T, CallExpr>) {
            collect_local_names(node.args[0].get(), names);
        }
    }, e->node);
}

} // namespace

void TypeChecker::declare_early_consts(const std::vector<const File*>& files,
                                       const std::vector<const std::unordered_map<std::string, size_t>*>& imports,
                                       SemaResult& res) {
    struct Pending {
        const ConstDecl* decl;
        const std::unordered_map<std::string, size_t>* imports;
        const Type* type;
    };
    std::vector<Pending> pending;
    for (size_t i = 0; i < files.size(); ++i) {
        for (const auto& decl : files[i]->decls) {
            const auto* cd = std::get_if<ConstDecl>(&decl.node);
            if (cd == nullptr || !is_early_const_expr(cd->init.get(), res.types)) continue;
            const Type* type = nullptr;
            if (cd->type) {
                const auto* named = std::get_if<NamedTypeExpr>(&cd->type->node);
                if (named == nullptr || !named->pkg_alias.empty() || !named->type_args.empty()) continue;
                type = res.types.lookup_builtin(named->name);
                if (type == nullptr || !(type->is_numeric() || type->is_bool() || type->is_string())) continue;
            }
            pending.push_back(Pending{cd, imports[i], type});
        }
    }
    PackageSema& p_sema = res.packages[current_pkg_id_];
    const auto saved_imports = current_file_imports_;
    // A constant can use one declared after it, so repeat until no more are known.
    for (bool progress = true; progress && !pending.empty();) {
        progress = false;
        PackageScopeGuard scope_guard(*this, current_pkg_id_, res);
        for (auto it = pending.begin(); it != pending.end();) {
            current_file_imports_ = it->imports;
            std::vector<std::string> names;
            collect_local_names(it->decl->init.get(), names);
            const auto& known = scopes_.back();
            if (!std::all_of(names.begin(), names.end(), [&](const std::string& n) { return known.contains(n); })) {
                ++it;
                continue;
            }
            auto value = eval_const_expr(it->decl->init.get(), it->type, res, false);
            if (!value || value->type == nullptr || (it->type != nullptr && value->type != it->type)) {
                ++it;
                continue;
            }
            const std::string& name = it->decl->name;
            const VarEntry entry{value->type, true, nullptr};
            scopes_.back()[name] = entry;
            pkg_global_scopes_[current_pkg_id_][name] = entry;
            const_value_scopes_.back()[name] = *value;
            p_sema.const_values[name] = std::move(*value);
            it = pending.erase(it);
            progress = true;
        }
    }
    current_file_imports_ = saved_imports;
}

void TypeChecker::register_package_declarations(const LoadedPackage& pkg, SemaResult& res) {
    PackageSema& p_sema = res.packages[pkg.id];
    std::unordered_set<std::string> top_names;
    // Returns false, after reporting, when the name is already taken.
    auto claim_top_name = [&](const std::string& name, SourceSpan span) {
        if (name == "_") return true;
        if (!top_names.insert(name).second) {
            diag_.report_error(span, std::format("redeclaration of top-level symbol '{}'", name));
            return false;
        }
        return true;
    };
    // Type declarations dropped as redeclarations; the first declaration of a name wins.
    std::unordered_set<const void*> dropped_type_decls;

    std::unordered_map<std::string, Type*> mutable_structs;
    std::unordered_map<std::string, Type*> mutable_interfaces;
    struct EnumToResolve {
        const EnumDecl* decl;
        Type* type;
        const std::unordered_map<std::string, size_t>* imports;
        std::string_view file;
    };
    std::vector<EnumToResolve> enum_decls;
    for (const auto& lf : pkg.files) {
        diag_.set_file(lf.path);
        auto imp_it = pkg.file_imports.find(&lf.ast);
        const std::unordered_map<std::string, size_t>* f_imps =
            (imp_it != pkg.file_imports.end()) ? &imp_it->second : nullptr;

        for (const auto& decl : lf.ast.decls) {
            if (const auto* st = std::get_if<StructDecl>(&decl.node)) {
                if (!claim_top_name(st->name, st->span)) {
                    dropped_type_decls.insert(st);
                    continue;
                }
                if (res.types.lookup_builtin(st->name) != nullptr) {
                    diag_.report_error(st->span, std::format("cannot shadow builtin type '{}'", st->name));
                    continue;
                }
                if (!st->type_params.empty()) {
                    p_sema.generic_structs.emplace(st->name, st);
                    p_sema.decl_file_imports[st] = f_imps;
                } else {
                    Type* ty = res.types.make_struct(pkg.id, st->name, st->is_public, st->is_attr);
                    p_sema.named_structs.emplace(st->name, ty);
                    mutable_structs.emplace(st->name, ty);
                    struct_decl_infos_[st] = ty->struct_info;
                }
            } else if (const auto* iface = std::get_if<InterfaceDecl>(&decl.node)) {
                if (!claim_top_name(iface->name, iface->span)) {
                    dropped_type_decls.insert(iface);
                    continue;
                }
                if (res.types.lookup_builtin(iface->name) != nullptr) {
                    diag_.report_error(iface->span, std::format("cannot shadow builtin type '{}'", iface->name));
                    continue;
                }
                if (!iface->type_params.empty()) {
                    p_sema.generic_interfaces.emplace(iface->name, iface);
                    p_sema.decl_file_imports[iface] = f_imps;
                } else {
                    Type* ty = res.types.make_interface(pkg.id, iface->name, iface->is_public);
                    p_sema.named_interfaces.emplace(iface->name, ty);
                    mutable_interfaces.emplace(iface->name, ty);
                }
            } else if (const auto* en = std::get_if<EnumDecl>(&decl.node)) {
                if (!claim_top_name(en->name, en->span)) continue;
                if (res.types.lookup_builtin(en->name) != nullptr) {
                    diag_.report_error(en->span, std::format("cannot shadow builtin type '{}'", en->name));
                    continue;
                }
                if (!en->type_params.empty()) {
                    p_sema.generic_enums.emplace(en->name, en);
                    p_sema.decl_file_imports[en] = f_imps;
                } else if (Type* ty = register_enum_decl(*en, pkg.id, p_sema, res)) {
                    enum_decls.push_back(EnumToResolve{en, ty, f_imps, lf.path});
                }
            } else if (const auto* ta = std::get_if<TypeAliasDecl>(&decl.node)) {
                if (!claim_top_name(ta->name, ta->span)) {
                    dropped_type_decls.insert(ta);
                    continue;
                }
                if (res.types.lookup_builtin(ta->name) != nullptr) {
                    diag_.report_error(ta->span, std::format("cannot shadow builtin type '{}'", ta->name));
                    continue;
                }
                if (!ta->type_params.empty()) {
                    p_sema.generic_type_aliases.emplace(ta->name, ta);
                } else {
                    p_sema.type_aliases.emplace(ta->name, ta);
                }
                p_sema.decl_file_imports[ta] = f_imps;
            }
        }
    }

    // Pre-register methods on generic structs before resolving concrete struct fields
    for (const auto& lf : pkg.files) {
        diag_.set_file(lf.path);
        auto imp_it = pkg.file_imports.find(&lf.ast);
        const std::unordered_map<std::string, size_t>* f_imps =
            (imp_it != pkg.file_imports.end()) ? &imp_it->second : nullptr;

        for (const auto& decl : lf.ast.decls) {
            if (const auto* fn = std::get_if<FuncDecl>(&decl.node)) {
                if (fn->receiver.has_value()) {
                    std::string st_name;
                    std::vector<std::string> param_names;
                    bool is_ptr = false;
                    if (extract_generic_receiver(*fn->receiver, st_name, param_names, is_ptr)) {
                        if (auto git = p_sema.generic_structs.find(st_name); git != p_sema.generic_structs.end()) {
                            if (param_names.size() != git->second->type_params.size()) {
                                diag_.report_error(fn->receiver->span,
                                                   std::format("generic receiver '{}' expects {} type parameter(s), got {}",
                                                               st_name, git->second->type_params.size(), param_names.size()));
                            } else {
                                p_sema.generic_struct_methods[st_name].push_back(fn);
                                p_sema.decl_file_imports[fn] = f_imps;
                            }
                        } else if (auto eit = p_sema.generic_enums.find(st_name); eit != p_sema.generic_enums.end()) {
                            if (param_names.size() != eit->second->type_params.size()) {
                                diag_.report_error(fn->receiver->span,
                                                   std::format("generic receiver '{}' expects {} type parameter(s), got {}",
                                                               st_name, eit->second->type_params.size(), param_names.size()));
                            } else {
                                p_sema.generic_enum_methods[st_name].push_back(fn);
                                p_sema.decl_file_imports[fn] = f_imps;
                            }
                        } else {
                            diag_.report_error(fn->receiver->span,
                                               std::format("cannot define generic receiver method on unknown or non-generic type '{}'", st_name));
                        }
                    }
                }
            }
        }
    }

    {
        std::vector<const File*> files;
        std::vector<const std::unordered_map<std::string, size_t>*> imports;
        for (const auto& lf : pkg.files) {
            files.push_back(&lf.ast);
            auto imp_it = pkg.file_imports.find(&lf.ast);
            imports.push_back(imp_it != pkg.file_imports.end() ? &imp_it->second : nullptr);
        }
        declare_early_consts(files, imports, res);
    }
    // Array lengths in declarations can name the package's constants.
    PackageScopeGuard scope_guard(*this, pkg.id, res);
    defer_mono_enum_finalize_ = true;
    for (const auto& e : enum_decls) {
        diag_.set_file(e.file);
        current_file_imports_ = e.imports;
        resolve_enum_decl(*e.decl, e.type, res);
    }
    defer_mono_enum_finalize_ = false;
    for (const auto& lf : pkg.files) {
        diag_.set_file(lf.path);
        auto imp_it = pkg.file_imports.find(&lf.ast);
        current_file_imports_ = (imp_it != pkg.file_imports.end()) ? &imp_it->second : nullptr;
        for (const auto& decl : lf.ast.decls) {
            if (const auto* ta = std::get_if<TypeAliasDecl>(&decl.node)) {
                if (dropped_type_decls.contains(ta) || !ta->type_params.empty()) continue;
                if (p_sema.type_aliases.contains(ta->name)) {
                    (void)resolve_type_alias(pkg.id, ta, ta->span, res);
                }
            }
        }
    }

    // Resolve struct fields and interface methods (using each file's import map)
    for (const auto& lf : pkg.files) {
        diag_.set_file(lf.path);
        auto imp_it = pkg.file_imports.find(&lf.ast);
        current_file_imports_ = (imp_it != pkg.file_imports.end()) ? &imp_it->second : nullptr;

        for (const auto& decl : lf.ast.decls) {
            if (const auto* st = std::get_if<StructDecl>(&decl.node)) {
                if (dropped_type_decls.contains(st)) continue;
                auto it = mutable_structs.find(st->name);
                if (it == mutable_structs.end()) continue;
                StructInfo* info = it->second->struct_info;
                for (const auto& f : st->fields) {
                    if (info->field_map.contains(f.name)) {
                        diag_.report_error(f.span,
                                           std::format("duplicate field '{}' in struct '{}'", f.name, st->name));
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
                    size_t idx = info->fields.size();
                    info->field_map.emplace(f.name, idx);
                    info->fields.push_back(StructFieldInfo{f.name, fty, f.is_public, idx, {}});
                }
            } else if (const auto* iface = std::get_if<InterfaceDecl>(&decl.node)) {
                if (dropped_type_decls.contains(iface)) continue;
                auto it = mutable_interfaces.find(iface->name);
                if (it == mutable_interfaces.end()) continue;
                InterfaceInfo* info = it->second->interface_info;
                for (const auto& m : iface->methods) {
                    if (info->method_map.contains(m.name)) {
                        diag_.report_error(m.span,
                                           std::format("duplicate method '{}' in interface '{}'", m.name, iface->name));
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
        }
    }

    finalize_payload_enums(res);

    // Register globals, constants, functions, methods
    for (const auto& lf : pkg.files) {
        diag_.set_file(lf.path);
        auto imp_it = pkg.file_imports.find(&lf.ast);
        current_file_imports_ = (imp_it != pkg.file_imports.end()) ? &imp_it->second : nullptr;

        for (const auto& decl : lf.ast.decls) {
            if (const auto* vd = std::get_if<VarDecl>(&decl.node)) {
                claim_top_name(vd->name, vd->span);
                p_sema.globals[vd->name] = GlobalSymbol{pkg.id, vd->name, nullptr, vd->is_public, false};
            } else if (const auto* cd = std::get_if<ConstDecl>(&decl.node)) {
                claim_top_name(cd->name, cd->span);
                p_sema.globals[cd->name] = GlobalSymbol{pkg.id, cd->name, nullptr, cd->is_public, true};
            } else if (const auto* fn = std::get_if<FuncDecl>(&decl.node)) {
                if (fn->receiver.has_value()) {
                    std::string st_name;
                    std::vector<std::string> param_names;
                    bool is_ptr = false;
                    if (extract_generic_receiver(*fn->receiver, st_name, param_names, is_ptr)) {
                        continue; // Already registered in generic_struct_methods
                    }
                    const Type* recv_ty = resolve_type_expr(fn->receiver->type.get(), res);
                    if (!recv_ty) continue;
                    const Type* base = recv_ty->is_pointer() ? recv_ty->elem : recv_ty;
                    if (!base->can_have_methods()) {
                        diag_.report_error(fn->receiver->span,
                                           "method receiver must be a struct, enum, or pointer to one");
                        continue;
                    }
                    if (base->type_owner_pkg_id() != pkg.id) {
                        diag_.report_error(fn->receiver->span,
                                           "cannot define method on type from another package");
                        continue;
                    }
                    if (base->is_user_struct() && base->struct_info->field_map.contains(fn->name)) {
                        diag_.report_error(fn->span,
                                           std::format("method '{}' conflicts with field of struct '{}'",
                                                       fn->name, base->name));
                        continue;
                    }
                    if (base->is_enum() && base->enum_info->variant_map.contains(fn->name)) {
                        diag_.report_error(fn->span,
                                           std::format("method '{}' conflicts with variant of enum '{}'",
                                                       fn->name, base->name));
                        continue;
                    }
                    auto& methods = base->is_enum() ? base->enum_info->methods : base->struct_info->methods;
                    if (methods.contains(fn->name) || generic_methods_.contains({base, fn->name})) {
                        diag_.report_error(fn->span,
                                           std::format("duplicate method '{}' on {} '{}'",
                                                       fn->name, base->is_enum() ? "enum" : "struct", base->name));
                        continue;
                    }
                    if (!fn->type_params.empty()) {
                        generic_methods_.emplace(std::make_pair(base, fn->name),
                                                 GenericMethodTemplate{fn, pkg.id, {}});
                        p_sema.decl_file_imports[fn] = current_file_imports_;
                        continue;
                    }
                    methods.emplace(fn->name, fn);

                    FuncSig sig;
                    sig.pkg_id = pkg.id;
                    sig.decl = fn;
                    sig.name = fn->name;
                    sig.is_public = fn->is_public;
                    sig.is_extern = fn->is_extern;
                    sig.receiver_type = recv_ty;
                    for (const auto& p : fn->params) {
                        sig.params.push_back(resolve_param_type(p, res));
                    }
                    sig.return_type = fn->return_type ? resolve_type_expr(fn->return_type.get(), res)
                                                      : res.types.void_t();
                    validate_func_params_and_intrinsic(diag_, p_sema, *fn, sig);
                    res.func_sigs.emplace(fn, std::move(sig));
                } else {
                    claim_top_name(fn->name, fn->span);
                    if (!fn->type_params.empty()) {
                        if (fn->is_intrinsic && !classify_intrinsic(p_sema, *fn)) {
                            diag_.report_error(fn->span, std::format("unknown compiler intrinsic '{}'", fn->name));
                        }
                        p_sema.generic_funcs.emplace(fn->name, fn);
                        p_sema.decl_file_imports[fn] = current_file_imports_;
                        continue;
                    }
                    p_sema.funcs.emplace(fn->name, fn);

                    FuncSig sig;
                    sig.pkg_id = pkg.id;
                    sig.decl = fn;
                    sig.name = fn->name;
                    sig.is_public = fn->is_public;
                    sig.is_extern = fn->is_extern;
                    for (const auto& p : fn->params) {
                        sig.params.push_back(resolve_param_type(p, res));
                    }
                    sig.return_type = fn->return_type ? resolve_type_expr(fn->return_type.get(), res)
                                                      : res.types.void_t();
                    validate_func_params_and_intrinsic(diag_, p_sema, *fn, sig);
                    res.func_sigs.emplace(fn, std::move(sig));
                }
            }
        }
    }
}

void TypeChecker::check_struct_cycles(const LoadedPackage& pkg, SemaResult& res) {
    std::unordered_map<const StructInfo*, int> state;
    auto dfs = [&](auto& self, const StructInfo* s, SourceSpan span) -> bool {
        int& st = state[s];
        if (st == 1) {
            diag_.report_error(span, std::format("invalid recursive struct '{}'", s->name));
            return false;
        }
        if (st == 2) return true;
        st = 1;
        for (const auto& f : s->fields) {
            const Type* type = f.type;
            while (type && type->is_array()) type = type->elem;
            if (type && type->is_struct() && type->struct_info->owner_pkg_id == pkg.id) {
                if (!self(self, type->struct_info, span)) return false;
            }
        }
        st = 2;
        return true;
    };

    const PackageSema& p_sema = res.packages[pkg.id];
    for (const auto& lf : pkg.files) {
        diag_.set_file(lf.path);
        for (const auto& decl : lf.ast.decls) {
            if (const auto* st = std::get_if<StructDecl>(&decl.node)) {
                if (auto it = p_sema.named_structs.find(st->name); it != p_sema.named_structs.end()) {
                    dfs(dfs, it->second->struct_info, st->span);
                }
            }
        }
    }
    for (const auto& lf : pkg.files) {
        diag_.set_file(lf.path);
        for (const auto& decl : lf.ast.decls) {
            if (const auto* st = std::get_if<StructDecl>(&decl.node); st && st->is_attr) {
                if (auto sit = struct_decl_infos_.find(st); sit != struct_decl_infos_.end()) {
                    for (size_t i = 0; i < sit->second->fields.size(); ++i) {
                        const auto& sf = sit->second->fields[i];
                        if (!is_valid_attr_field_type(sf.type)) {
                            SourceSpan fsp = (i < st->fields.size()) ? st->fields[i].span : st->span;
                            diag_.report_error(fsp,
                                               std::format("attribute struct field '{}' cannot have non-constant type '{}'",
                                                           sf.name, sf.type ? sf.type->name : "<err>"));
                        }
                    }
                }
            }
        }
    }
}

// Checks that a package-level initializer is a compile-time value and records
// the value for codegen. Nothing runs before main to evaluate any other kind.
void TypeChecker::check_global_initializer(const std::string& name, const Expr* init, const Type* ty,
                                           SemaResult& res) {
    const Type* value_ty = ty;
    if (ty->is_any()) {
        if (const auto* call = std::get_if<CallExpr>(&init->node)) {
            auto rc = res.calls.find(call);
            if (rc != res.calls.end() && rc->second.kind == ResolvedCall::Kind::Conversion &&
                rc->second.conversion_target->is_any()) {
                init = call->args[0].get();
            }
        }
        if (sema_detail::is_nil_lit(init)) return;
        auto source = res.expr_types.find(init);
        if (source == res.expr_types.end() || source->second == nullptr) return;
        value_ty = source->second;
    }
    auto value = eval_const_expr(init, value_ty, res, false);
    if (value && value->type == value_ty) {
        res.comptime_expr_values[init] = std::move(*value);
    } else {
        diag_.report_error(init->span,
                           std::format("initializer of package-level '{}' must be a compile-time value or nil", name));
    }
}

// Returns the type of a package-level variable or constant, or null if it has none.
template <typename DeclT>
const Type* TypeChecker::check_global(const DeclT& decl, PackageSema& p_sema, SemaResult& res) {
    const size_t prior_diags = diag_.diagnostics().size();
    constexpr bool is_const = std::is_same_v<DeclT, ConstDecl>;
    const Type* decl_ty = decl.type ? resolve_type_expr(decl.type.get(), res) : nullptr;
    if (decl_ty && decl_ty->is_tuple()) {
        diag_.report_error(decl.span, is_const ? "constant cannot have tuple type"
                                               : "global variable cannot have tuple type");
    }
    const Type* init_ty = decl.init ? check_expr(decl.init.get(), res, decl_ty) : nullptr;
    if (init_ty && init_ty->is_tuple()) {
        diag_.report_error(decl.span, is_const ? "cannot initialize constant with multiple values"
                                               : "cannot initialize global variable with multiple values");
    }
    if (decl_ty && init_ty && !is_assignable(decl_ty, decl.init.get(), res)) {
        diag_.report_error(decl.span, std::format("cannot initialize {} '{}' of type '{}' with '{}'",
                                                  is_const ? "const" : "global",
                                                  decl.name, decl_ty->name, init_ty->name));
    }
    const Type* ty = decl_ty ? decl_ty : init_ty;
    if (ty == nullptr) return nullptr;
    if (ty->is_nil()) {
        diag_.report_error(decl.span, "cannot use untyped 'nil' without an explicit type");
        return nullptr;
    }
    if (init_ty && diag_.diagnostics().size() == prior_diags) {
        check_global_initializer(decl.name, decl.init.get(), ty, res);
    }
    p_sema.globals[decl.name].type = ty;
    const VarEntry entry{ty, is_const, nullptr};
    scopes_.back()[decl.name] = entry;
    pkg_global_scopes_[current_pkg_id_][decl.name] = entry;
    return ty;
}

void TypeChecker::check_globals(const File& file, PackageSema& p_sema, SemaResult& res) {
    for (const auto& decl : file.decls) {
        if (const auto* vd = std::get_if<VarDecl>(&decl.node)) {
            if (const Type* ty = check_global(*vd, p_sema, res)) res.global_var_types[vd] = ty;
        } else if (const auto* cd = std::get_if<ConstDecl>(&decl.node)) {
            const Type* ty = check_global(*cd, p_sema, res);
            if (ty == nullptr) continue;
            res.global_const_types[cd] = ty;
            if (ty->is_any()) continue;
            if (auto value = res.comptime_expr_values.find(cd->init.get());
                value != res.comptime_expr_values.end()) {
                p_sema.const_values[cd->name] = value->second;
                const_value_scopes_.back()[cd->name] = value->second;
            }
        }
    }
}

void TypeChecker::check_package(const LoadedPackage& pkg, SemaResult& res,
                                bool is_root_pkg, EntryMode entry_mode) {
    PackageSema& p_sema = res.packages[pkg.id];
    push_scope(); // package-level globals scope

    // Initializers can use the size of any struct in the package, so packing must be known first
    for (const auto& lf : pkg.files) {
        auto imp_it = pkg.file_imports.find(&lf.ast);
        current_file_imports_ = (imp_it != pkg.file_imports.end()) ? &imp_it->second : nullptr;
        mark_packed_structs(lf.ast, res);
    }

    // Resolve & typecheck all package-level vars/consts across all files
    for (const auto& lf : pkg.files) {
        diag_.set_file(lf.path);
        auto imp_it = pkg.file_imports.find(&lf.ast);
        current_file_imports_ = (imp_it != pkg.file_imports.end()) ? &imp_it->second : nullptr;
        check_globals(lf.ast, p_sema, res);
    }

    // Validate & evaluate attributes on all concrete structs and fields
    for (const auto& lf : pkg.files) {
        diag_.set_file(lf.path);
        auto imp_it = pkg.file_imports.find(&lf.ast);
        current_file_imports_ = (imp_it != pkg.file_imports.end()) ? &imp_it->second : nullptr;

        for (const auto& decl : lf.ast.decls) {
            if (const auto* st = std::get_if<StructDecl>(&decl.node); st && st->type_params.empty()) {
                auto sit = struct_decl_infos_.find(st);
                if (sit == struct_decl_infos_.end()) continue;
                StructInfo* sinfo = sit->second;
                check_attrs(st->attrs, sinfo->attrs, res);
                apply_packed_attr(p_sema.named_structs.at(st->name), st->span, res);
                for (const auto& f : st->fields) {
                    if (f.attrs.empty()) continue;
                    if (auto fit = sinfo->field_map.find(f.name); fit != sinfo->field_map.end()) {
                        check_attrs(f.attrs, sinfo->fields[fit->second].attrs, res);
                    }
                }
            } else if (const auto* fn = std::get_if<FuncDecl>(&decl.node)) {
                check_func_hints(*fn, res);
            }
        }
    }

    // Typecheck all function & method bodies
    for (const auto& lf : pkg.files) {
        diag_.set_file(lf.path);
        auto imp_it = pkg.file_imports.find(&lf.ast);
        current_file_imports_ = (imp_it != pkg.file_imports.end()) ? &imp_it->second : nullptr;

        for (const auto& decl : lf.ast.decls) {
            if (const auto* fn = std::get_if<FuncDecl>(&decl.node)) {
                if (!fn->is_extern && !fn->is_intrinsic && res.func_sigs.contains(fn)) {
                    check_function(*fn, res);
                }
                check_runtime_mode(*fn, res);
                if (!is_root_pkg || lf.kind == SourceKind::Ordinary || fn->receiver || fn->is_extern || fn->is_intrinsic) {
                    continue;
                }
                if (entry_mode == EntryMode::Benchmark && fn->name.starts_with("bench_")) {
                    check_benchmark(*fn, res);
                } else if (entry_mode == EntryMode::Test && lf.kind == SourceKind::Test && fn->name.starts_with("test_")) {
                    if (!fn->type_params.empty()) {
                        diag_.report_error(fn->span, "test function cannot be generic");
                        continue;
                    }
                    const FuncSig& sig = res.func_sigs.at(fn);
                    bool ok = false;
                    bool takes_t = false;
                    if (!sig.return_type) continue;
                    if (sig.return_type->is_void() && sig.params.empty()) {
                        ok = true;
                        takes_t = false;
                    } else if (sig.return_type->is_void() && sig.params.size() == 1 &&
                               sig.params[0] != nullptr && sig.params[0]->is_pointer() &&
                               sig.params[0]->elem->is_struct() &&
                               sig.params[0]->elem->struct_info->name == "T" &&
                               res.packages[sig.params[0]->elem->struct_info->owner_pkg_id].name == "testing") {
                        ok = true;
                        takes_t = true;
                    }
                    if (!ok) {
                        diag_.report_error(fn->span,
                                           std::format("test function '{}' must have signature 'fn {}() void' or 'fn {}(t *testing.T) void'",
                                                       fn->name, fn->name, fn->name));
                    } else {
                        res.test_funcs.push_back(TestFuncInfo{pkg.id, fn, takes_t});
                    }
                }
            }
        }
    }

    pop_scope();

    if (is_root_pkg && entry_mode == EntryMode::Main) {
        if (auto it = p_sema.funcs.find("main"); it != p_sema.funcs.end()) {
            diag_.set_file(declaration_file(it->second));
            check_entry_main(*it->second, res);
        } else if (auto git = p_sema.generic_funcs.find("main"); git != p_sema.generic_funcs.end()) {
            diag_.set_file(declaration_file(git->second));
            diag_.report_error(git->second->span, "fn main cannot be generic");
        }
    }
}

void TypeChecker::check_benchmark(const FuncDecl& fn, SemaResult& res) {
    if (!fn.type_params.empty()) {
        diag_.report_error(fn.span, "benchmark function cannot be generic");
        return;
    }
    const FuncSig& sig = res.func_sigs.at(&fn);
    const Type* param = sig.params.size() == 1 ? sig.params.front() : nullptr;
    const PackageSema* bench = nullptr;
    if (param && param->is_pointer() && param->elem->is_struct()) {
        const StructInfo& type = *param->elem->struct_info;
        const PackageSema& owner = res.packages[type.owner_pkg_id];
        if (type.name == "B" && owner.std_package_path == "bench") {
            bench = &owner;
        }
    }
    if (!bench || !sig.return_type || !sig.return_type->is_void() || sig.is_variadic) {
        diag_.report_error(fn.span, std::format(
            "benchmark function '{}' must have signature 'fn {}(b *bench.B) void'", fn.name, fn.name));
        return;
    }

    if (!res.benchmark_runner) {
        const auto runner = bench->funcs.find("run_benchmark");
        if (runner == bench->funcs.end()) {
            diag_.report_error(fn.span, "standard bench package is missing its benchmark runner");
            return;
        }
        const FuncSig& runner_sig = res.func_sigs.at(runner->second);
        const auto* callback = res.types.func_of({param}, res.types.void_t());
        if (runner_sig.is_extern || runner_sig.is_intrinsic || runner_sig.is_variadic ||
            runner_sig.return_type != res.types.void_t() ||
            runner_sig.params.size() != 2 || runner_sig.params[0] != res.types.string_t() ||
            runner_sig.params[1] != callback) {
            diag_.report_error(fn.span, "standard bench package has an invalid benchmark runner");
            return;
        }
        res.benchmark_runner = runner->second;
    }
    res.benchmark_funcs.push_back(&fn);
}

} // namespace baf_lang
