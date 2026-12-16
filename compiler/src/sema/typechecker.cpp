#include "sema/typechecker_internal.hpp"

#include <format>
#include <unordered_set>
#include <utility>

namespace baf_lang {

using sema_detail::extract_generic_receiver;
using sema_detail::validate_func_params_and_intrinsic;
using sema_detail::validate_interface_method_param;

TypeChecker::TypeChecker(DiagnosticEngine& diag, std::string_view editor_file)
    : diag_(diag), editor_file_(editor_file) {}

std::string_view TypeChecker::declaration_file(const void* decl) const {
    auto it = declaration_files_.find(decl);
    return it == declaration_files_.end() ? std::string_view{} : it->second;
}

void TypeChecker::push_scope() {
    scopes_.emplace_back();
    local_const_scopes_.emplace_back();
}

void TypeChecker::pop_scope() {
    scopes_.pop_back();
    local_const_scopes_.pop_back();
}

bool TypeChecker::declare_local(const std::string& name, const Type* ty, bool is_const,
                                const void* decl_node, SourceSpan span) {
    if (name == "_") {
        return true;
    }
    auto& top = scopes_.back();
    if (top.contains(name)) {
        diag_.report_error(span, std::format("redeclaration of '{}'", name));
        return false;
    }
    top.emplace(name, VarEntry{ty, is_const, decl_node});
    return true;
}

std::optional<TypeChecker::VarEntry> TypeChecker::lookup_var(const std::string& name) const {
    for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it) {
        if (auto found = it->find(name); found != it->end()) {
            return found->second;
        }
    }
    return std::nullopt;
}

std::optional<std::pair<TypeChecker::VarEntry, size_t>>
TypeChecker::lookup_var_with_scope(const std::string& name) const {
    for (size_t i = scopes_.size(); i > 0; --i) {
        size_t idx = i - 1;
        if (auto found = scopes_[idx].find(name); found != scopes_[idx].end()) {
            return std::make_pair(found->second, idx);
        }
    }
    return std::nullopt;
}

std::optional<size_t> TypeChecker::lookup_import(const std::string& alias) const {
    if (current_file_imports_ == nullptr) {
        return std::nullopt;
    }
    if (auto it = current_file_imports_->find(alias); it != current_file_imports_->end()) {
        return it->second;
    }
    return std::nullopt;
}

std::expected<SemaResult, std::string> TypeChecker::check(const File& file, std::string_view std_package_path) {
    declaration_files_.clear();
    SemaResult res;
    res.packages.resize(1);
    res.packages[0].id = 0;
    res.packages[0].std_package_path = std_package_path;

    current_pkg_id_ = 0;
    current_file_imports_ = nullptr;
    scopes_.clear();
    local_const_scopes_.clear();
    comptime_field_scopes_.clear();
    struct_decl_infos_.clear();
    pkg_global_scopes_.assign(1, {});
    func_frames_.clear();
    type_param_scopes_.clear();
    mono_struct_cache_.clear();
    mono_iface_cache_.clear();
    mono_func_cache_.clear();
    generic_methods_.clear();
    mono_worklist_.clear();
    mono_counter_ = 0;

    // Pass 1a: Register struct and interface names (concrete and generic)
    std::unordered_set<std::string> top_names;
    auto claim_top_name = [&](const std::string& name, SourceSpan span) {
        if (name == "_") return;
        if (!top_names.insert(name).second) {
            diag_.report_error(span, std::format("redeclaration of top-level symbol '{}'", name));
        }
    };

    std::unordered_map<std::string, Type*> mutable_structs;
    std::unordered_map<std::string, Type*> mutable_interfaces;
    for (const auto& decl : file.decls) {
        if (const auto* st = std::get_if<StructDecl>(&decl.node)) {
            claim_top_name(st->name, st->span);
            if (res.types.lookup_builtin(st->name) != nullptr) {
                diag_.report_error(st->span, std::format("cannot shadow builtin type '{}'", st->name));
                continue;
            }
            if (!st->type_params.empty()) {
                res.packages[0].generic_structs.emplace(st->name, st);
            } else {
                Type* ty = res.types.make_struct(0, st->name, st->is_public, st->is_attr);
                res.packages[0].named_structs.emplace(st->name, ty);
                mutable_structs.emplace(st->name, ty);
                struct_decl_infos_[st] = ty->struct_info;
            }
        } else if (const auto* iface = std::get_if<InterfaceDecl>(&decl.node)) {
            claim_top_name(iface->name, iface->span);
            if (res.types.lookup_builtin(iface->name) != nullptr) {
                diag_.report_error(iface->span, std::format("cannot shadow builtin type '{}'", iface->name));
                continue;
            }
            if (!iface->type_params.empty()) {
                res.packages[0].generic_interfaces.emplace(iface->name, iface);
            } else {
                Type* ty = res.types.make_interface(0, iface->name, iface->is_public);
                res.packages[0].named_interfaces.emplace(iface->name, ty);
                mutable_interfaces.emplace(iface->name, ty);
            }
        }
    }

    // Pass 1b (Part 1): Pre-register methods on generic structs so any instantiation has all methods
    for (const auto& decl : file.decls) {
        if (const auto* fn = std::get_if<FuncDecl>(&decl.node)) {
            if (fn->receiver.has_value()) {
                std::string st_name;
                std::vector<std::string> param_names;
                bool is_ptr = false;
                if (extract_generic_receiver(*fn->receiver, st_name, param_names, is_ptr)) {
                    auto git = res.packages[0].generic_structs.find(st_name);
                    if (git == res.packages[0].generic_structs.end()) {
                        diag_.report_error(fn->receiver->span,
                                           std::format("cannot define generic receiver method on unknown or non-generic struct '{}'", st_name));
                    } else if (param_names.size() != git->second->type_params.size()) {
                        diag_.report_error(fn->receiver->span,
                                           std::format("generic receiver '{}' expects {} type parameter(s), got {}",
                                                       st_name, git->second->type_params.size(), param_names.size()));
                    } else {
                        res.packages[0].generic_struct_methods[st_name].push_back(fn);
                    }
                }
            }
        }
    }

    // Pass 1b (Part 2): Resolve non-generic struct fields and interface methods
    for (const auto& decl : file.decls) {
        if (const auto* st = std::get_if<StructDecl>(&decl.node)) {
            auto it = mutable_structs.find(st->name);
            if (it == mutable_structs.end()) continue;
            StructInfo* info = it->second->struct_info;
            for (const auto& f : st->fields) {
                if (info->field_map.contains(f.name)) {
                    diag_.report_error(f.span, std::format("duplicate field '{}' in struct '{}'", f.name, st->name));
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
            auto it = mutable_interfaces.find(iface->name);
            if (it == mutable_interfaces.end()) continue;
            InterfaceInfo* info = it->second->interface_info;
            for (const auto& m : iface->methods) {
                if (info->method_map.contains(m.name)) {
                    diag_.report_error(m.span, std::format("duplicate method '{}' in interface '{}'", m.name, iface->name));
                    continue;
                }
                InterfaceMethodSig msig;
                msig.name = m.name;
                for (const auto& p : m.params) {
                    const Type* pty = resolve_type_expr(p.type.get(), res);
                    validate_interface_method_param(diag_, p, pty);
                    msig.params.push_back(pty);
                }
                msig.return_type = m.return_type ? resolve_type_expr(m.return_type.get(), res) : res.types.void_t();
                size_t idx = info->methods.size();
                info->method_map.emplace(m.name, idx);
                info->methods.push_back(std::move(msig));
            }
        }
    }

    // Pass 1c: Globals, constants, functions, methods
    for (const auto& decl : file.decls) {
        if (const auto* vd = std::get_if<VarDecl>(&decl.node)) {
            claim_top_name(vd->name, vd->span);
            res.packages[0].globals[vd->name] = GlobalSymbol{0, vd->name, nullptr, vd->is_public, false};
        } else if (const auto* cd = std::get_if<ConstDecl>(&decl.node)) {
            claim_top_name(cd->name, cd->span);
            res.packages[0].globals[cd->name] = GlobalSymbol{0, cd->name, nullptr, cd->is_public, true};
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
                if (!base->is_struct()) {
                    diag_.report_error(fn->receiver->span, "method receiver must be a struct or pointer to struct");
                    continue;
                }
                StructInfo* sinfo = base->struct_info;
                if (sinfo->field_map.contains(fn->name)) {
                    diag_.report_error(fn->span, std::format("method '{}' conflicts with field of struct '{}'",
                                                             fn->name, sinfo->name));
                    continue;
                }
                if (sinfo->methods.contains(fn->name) || generic_methods_.contains({sinfo, fn->name})) {
                    diag_.report_error(fn->span, std::format("duplicate method '{}' on struct '{}'",
                                                             fn->name, sinfo->name));
                    continue;
                }
                if (!fn->type_params.empty()) {
                    generic_methods_.emplace(std::make_pair(sinfo, fn->name),
                                             GenericMethodTemplate{fn, 0, {}});
                    continue;
                }
                sinfo->methods.emplace(fn->name, fn);
                FuncSig sig;
                sig.pkg_id = 0;
                sig.decl = fn;
                sig.name = fn->name;
                sig.is_public = fn->is_public;
                sig.is_extern = fn->is_extern;
                sig.receiver_type = recv_ty;
                for (const auto& p : fn->params) {
                    sig.params.push_back(resolve_type_expr(p.type.get(), res));
                }
                sig.return_type = fn->return_type ? resolve_type_expr(fn->return_type.get(), res) : res.types.void_t();
                validate_func_params_and_intrinsic(diag_, res.packages[0], *fn, sig);
                res.func_sigs.emplace(fn, std::move(sig));
            } else {
                claim_top_name(fn->name, fn->span);
                if (!fn->type_params.empty()) {
                    res.packages[0].generic_funcs.emplace(fn->name, fn);
                    continue;
                }
                res.packages[0].funcs.emplace(fn->name, fn);
                FuncSig sig;
                sig.pkg_id = 0;
                sig.decl = fn;
                sig.name = fn->name;
                sig.is_public = fn->is_public;
                sig.is_extern = fn->is_extern;
                for (const auto& p : fn->params) {
                    sig.params.push_back(resolve_type_expr(p.type.get(), res));
                }
                sig.return_type = fn->return_type ? resolve_type_expr(fn->return_type.get(), res) : res.types.void_t();
                validate_func_params_and_intrinsic(diag_, res.packages[0], *fn, sig);
                res.func_sigs.emplace(fn, std::move(sig));
            }
        }
    }

    // Check struct value cycles
    std::unordered_map<const StructInfo*, int> cycle_state;
    auto dfs = [&](auto& self, const StructInfo* s, SourceSpan span) -> bool {
        int& st = cycle_state[s];
        if (st == 1) {
            diag_.report_error(span, std::format("invalid recursive struct '{}'", s->name));
            return false;
        }
        if (st == 2) return true;
        st = 1;
        for (const auto& f : s->fields) {
            if (f.type && f.type->is_struct() && !self(self, f.type->struct_info, span)) return false;
        }
        st = 2;
        return true;
    };
    if (!diag_.has_errors()) {
        for (const auto& decl : file.decls) {
            if (const auto* st = std::get_if<StructDecl>(&decl.node)) {
                if (auto it = res.packages[0].named_structs.find(st->name); it != res.packages[0].named_structs.end()) {
                    dfs(dfs, it->second->struct_info, st->span);
                }
            }
        }
        for (const auto& decl : file.decls) {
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

    push_scope(); // package-level globals scope
    for (const auto& decl : file.decls) {
        if (const auto* vd = std::get_if<VarDecl>(&decl.node)) {
            const Type* decl_ty = vd->type ? resolve_type_expr(vd->type.get(), res) : nullptr;
            if (decl_ty && decl_ty->is_tuple()) {
                diag_.report_error(vd->span, "global variable cannot have tuple type");
            }
            const Type* init_ty = vd->init ? check_expr(vd->init.get(), res, decl_ty) : nullptr;
            if (init_ty && init_ty->is_tuple()) {
                diag_.report_error(vd->span, "cannot initialize global variable with multiple values");
            }
            if (decl_ty && vd->init && init_ty && !is_assignable(decl_ty, vd->init.get(), res)) {
                diag_.report_error(vd->span, std::format("cannot initialize global '{}' of type '{}' with '{}'",
                                                         vd->name, decl_ty->name, init_ty->name));
            }
            const Type* final_ty = decl_ty ? decl_ty : init_ty;
            if (final_ty && final_ty->is_nil()) {
                diag_.report_error(vd->span, "cannot use untyped 'nil' without an explicit type");
            } else if (final_ty) {
                if (final_ty->is_any()) check_global_any_initializer(vd->init.get(), res);
                res.packages[0].globals[vd->name].type = final_ty;
                res.global_var_types[vd] = final_ty;
                scopes_.back()[vd->name] = VarEntry{final_ty, false, nullptr};
            }
        } else if (const auto* cd = std::get_if<ConstDecl>(&decl.node)) {
            const Type* decl_ty = cd->type ? resolve_type_expr(cd->type.get(), res) : nullptr;
            if (decl_ty && decl_ty->is_tuple()) {
                diag_.report_error(cd->span, "constant cannot have tuple type");
            }
            const Type* init_ty = cd->init ? check_expr(cd->init.get(), res, decl_ty) : nullptr;
            if (init_ty && init_ty->is_tuple()) {
                diag_.report_error(cd->span, "cannot initialize constant with multiple values");
            }
            if (decl_ty && cd->init && init_ty && !is_assignable(decl_ty, cd->init.get(), res)) {
                diag_.report_error(cd->span, std::format("cannot initialize const '{}' of type '{}' with '{}'",
                                                         cd->name, decl_ty->name, init_ty->name));
            }
            const Type* final_ty = decl_ty ? decl_ty : init_ty;
            if (final_ty) {
                if (final_ty->is_any()) check_global_any_initializer(cd->init.get(), res);
                res.packages[0].globals[cd->name].type = final_ty;
                res.global_const_types[cd] = final_ty;
                scopes_.back()[cd->name] = VarEntry{final_ty, true, nullptr};
                if (cd->init) {
                    if (auto cv = eval_const_expr(cd->init.get(), final_ty, res, false)) {
                        res.packages[0].const_values[cd->name] = *cv;
                        if (!local_const_scopes_.empty()) {
                            local_const_scopes_.back()[cd->name] = *cv;
                        }
                    }
                }
            }
        }
    }
    pkg_global_scopes_[0] = scopes_.back();

    for (const auto& decl : file.decls) {
        if (const auto* st = std::get_if<StructDecl>(&decl.node); st && st->type_params.empty()) {
            auto sit = struct_decl_infos_.find(st);
            if (sit == struct_decl_infos_.end()) continue;
            StructInfo* sinfo = sit->second;
            check_attrs(st->attrs, sinfo->attrs, res);
            for (const auto& f : st->fields) {
                if (f.attrs.empty()) continue;
                if (auto fit = sinfo->field_map.find(f.name); fit != sinfo->field_map.end()) {
                    check_attrs(f.attrs, sinfo->fields[fit->second].attrs, res);
                }
            }
        }
    }

    for (const auto& decl : file.decls) {
        if (const auto* fn = std::get_if<FuncDecl>(&decl.node)) {
            if (!fn->is_extern && !fn->is_intrinsic && res.func_sigs.contains(fn)) {
                check_function(*fn, res);
            }
        }
    }
    pop_scope();

    drain_mono_worklist(res);

    if (auto it = res.packages[0].funcs.find("main"); it != res.packages[0].funcs.end()) {
        check_entry_main(*it->second, res);
    } else if (auto git = res.packages[0].generic_funcs.find("main"); git != res.packages[0].generic_funcs.end()) {
        diag_.report_error(git->second->span, "fn main cannot be generic");
    }

    if (diag_.has_errors()) {
        return std::unexpected("typecheck failed");
    }
    return res;
}

void TypeChecker::check_entry_main(const FuncDecl& fn, SemaResult& res) {
    const FuncSig& sig = res.func_sigs.at(&fn);
    if (!sig.return_type) return;
    if (!sig.params.empty() || (!sig.return_type->is_void() && sig.return_type != res.types.error_t())) {
        diag_.report_error(fn.span, "fn main must have signature 'fn main() void' or 'fn main() error'");
        return;
    }
    res.entry_main = &fn;
}

std::expected<SemaResult, std::string> TypeChecker::check_program(const Program& prog) {
    auto res = analyze_program(prog);
    if (diag_.has_errors()) {
        return std::unexpected("typecheck failed");
    }
    return res;
}

SemaResult TypeChecker::analyze_program(const Program& prog) {
    DiagnosticEngine::FileScope file_scope(diag_, {});
    declaration_files_.clear();
    SemaResult res;
    res.packages.resize(prog.packages.size());
    scopes_.clear();
    local_const_scopes_.clear();
    comptime_field_scopes_.clear();
    struct_decl_infos_.clear();
    pkg_global_scopes_.assign(prog.packages.size(), {});
    func_frames_.clear();
    type_param_scopes_.clear();
    mono_struct_cache_.clear();
    mono_iface_cache_.clear();
    mono_func_cache_.clear();
    generic_methods_.clear();
    mono_worklist_.clear();
    mono_counter_ = 0;

    // Packages are already in topological order (dependencies first).
    for (const auto& pkg : prog.packages) {
        for (const auto& file : pkg.files) {
            for (const auto& decl : file.ast.decls) {
                std::visit([&](const auto& node) { declaration_files_.emplace(&node, file.path); }, decl.node);
            }
        }
        current_pkg_id_ = pkg.id;
        res.packages[pkg.id].id = pkg.id;
        res.packages[pkg.id].name = pkg.name;
        res.packages[pkg.id].std_package_path = pkg.std_package_path;

        register_package_declarations(pkg, res);
        if (!diag_.has_errors()) {
            check_struct_cycles(pkg, res);
        }
        check_package(pkg, res, pkg.id == prog.root_pkg_id, prog.entry_mode);
    }

    drain_mono_worklist(res);

    return res;
}

} // namespace baf_lang
