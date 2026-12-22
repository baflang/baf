#include "sema/typechecker_internal.hpp"

#include <algorithm>
#include <format>
#include <tuple>
#include <unordered_set>
#include <utility>

namespace baf_lang {

using sema_detail::extract_generic_receiver;
using sema_detail::classify_intrinsic;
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
    const_value_scopes_.emplace_back();
}

void TypeChecker::pop_scope() {
    struct UnusedItem {
        uint32_t line;
        uint32_t col;
        std::string name;
        SourceSpan span;
        bool is_const;
    };
    std::vector<UnusedItem> unused;
    for (const auto& [name, entry] : scopes_.back()) {
        if (entry.track_unused && !entry.used) {
            unused.push_back(UnusedItem{entry.span.start.line, entry.span.start.col, name, entry.span, entry.is_const});
        }
    }
    std::ranges::sort(unused, [](const UnusedItem& a, const UnusedItem& b) {
        return std::tie(a.line, a.col, a.name) < std::tie(b.line, b.col, b.name);
    });
    for (const auto& item : unused) {
        diag_.report_warning(item.span,
                             std::format("unused {} '{}'", item.is_const ? "constant" : "variable", item.name));
    }
    scopes_.pop_back();
    const_value_scopes_.pop_back();
}

TypeChecker::PackageScopeGuard::PackageScopeGuard(TypeChecker& checker, size_t pkg_id, const SemaResult& res)
    : checker_(checker),
      scopes_{checker.pkg_global_scopes_[pkg_id]},
      const_value_scopes_{res.packages[pkg_id].const_values} {
    swap_scopes();
}

TypeChecker::PackageScopeGuard::~PackageScopeGuard() {
    swap_scopes();
}

void TypeChecker::PackageScopeGuard::swap_scopes() noexcept {
    scopes_.swap(checker_.scopes_);
    const_value_scopes_.swap(checker_.const_value_scopes_);
    comptime_field_scopes_.swap(checker_.comptime_field_scopes_);
}

bool TypeChecker::declare_local(const std::string& name, const Type* ty, bool is_const,
                                const void* decl_node, SourceSpan span, SemaResult& res, SourceSpan name_span,
                                bool track_unused,
                                TypeSwitchState* ts_owner) {
    if (name == "_") {
        return true;
    }
    auto& top = scopes_.back();
    if (top.contains(name)) {
        diag_.report_error(span, std::format("redeclaration of '{}'", name));
        return false;
    }
    const bool warn = track_unused && !in_generic_instance() && name.find(' ') == std::string::npos;
    top.emplace(name, VarEntry{ty, is_const, decl_node, warn, false, span, ts_owner});
    record_editor_hover(res, name_span, ty, name);
    if (!is_const && decl_node != nullptr && ty != nullptr &&
        (sema_detail::layout_of(ty).size > kMaxStackValueBytes ||
         (sema_detail::traced_ref_count(ty) > kMaxMirroredRefs && sema_detail::has_traced_array(ty)))) {
        large_locals_.push_back(decl_node);
    }
    return true;
}

void TypeChecker::record_editor_hover(SemaResult& res, SourceSpan span, const Type* type, std::string_view name) {
    if (editor_file_.empty() || editor_file_ != diag_.file() || type == nullptr || name == "_" ||
        name.find(' ') != std::string_view::npos || span.end.offset <= span.start.offset) return;
    res.editor_hovers.push_back(EditorHover{span, std::string(name), type});
}

void TypeChecker::mark_var_used(const std::string& name, size_t scope_idx) {
    if (scope_idx >= scopes_.size()) return;
    if (auto it = scopes_[scope_idx].find(name); it != scopes_[scope_idx].end()) {
        it->second.used = true;
        if (it->second.ts_owner != nullptr) {
            it->second.ts_owner->bind_used = true;
        }
    }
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

const ConstVal* TypeChecker::lookup_const(const std::string& name, bool mark_used) {
    const auto found = lookup_var_with_scope(name);
    if (!found) return nullptr;
    const auto& values = const_value_scopes_[found->second];
    const auto value = values.find(name);
    if (value == values.end()) return nullptr;
    if (mark_used) {
        mark_var_used(name, found->second);
    }
    return &value->second;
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
    const_value_scopes_.clear();
    comptime_field_scopes_.clear();
    struct_decl_infos_.clear();
    pkg_global_scopes_.assign(1, {});
    func_frames_.clear();
    current_func_ = nullptr;
    type_param_scopes_.clear();
    mono_struct_cache_.clear();
    mono_iface_cache_.clear();
    mono_enum_cache_.clear();
    mono_func_cache_.clear();
    generic_methods_.clear();
    mono_worklist_.clear();
    untraced_checks_.clear();
    bit_cast_checks_.clear();
    large_locals_.clear();
    unsafe_use_site_.reset();
    mono_counter_ = 0;
    unfinished_payload_enums_.clear();
    defer_mono_enum_finalize_ = false;
    enum_inst_depth_ = 0;
    suppress_use_ident_ = nullptr;

    // Pass 1a: Register struct and interface names (concrete and generic)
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
    std::vector<std::pair<const EnumDecl*, Type*>> enum_decls;
    for (const auto& decl : file.decls) {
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
                res.packages[0].generic_structs.emplace(st->name, st);
            } else {
                Type* ty = res.types.make_struct(0, st->name, st->is_public, st->is_attr);
                res.packages[0].named_structs.emplace(st->name, ty);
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
                res.packages[0].generic_interfaces.emplace(iface->name, iface);
            } else {
                Type* ty = res.types.make_interface(0, iface->name, iface->is_public);
                res.packages[0].named_interfaces.emplace(iface->name, ty);
                mutable_interfaces.emplace(iface->name, ty);
            }
        } else if (const auto* en = std::get_if<EnumDecl>(&decl.node)) {
            if (!claim_top_name(en->name, en->span)) continue;
            if (res.types.lookup_builtin(en->name) != nullptr) {
                diag_.report_error(en->span, std::format("cannot shadow builtin type '{}'", en->name));
                continue;
            }
            if (!en->type_params.empty()) {
                res.packages[0].generic_enums.emplace(en->name, en);
            } else if (Type* ty = register_enum_decl(*en, 0, res.packages[0], res)) {
                enum_decls.emplace_back(en, ty);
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
                res.packages[0].generic_type_aliases.emplace(ta->name, ta);
            } else {
                res.packages[0].type_aliases.emplace(ta->name, ta);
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
                    if (auto git = res.packages[0].generic_structs.find(st_name);
                        git != res.packages[0].generic_structs.end()) {
                        if (param_names.size() != git->second->type_params.size()) {
                            diag_.report_error(fn->receiver->span,
                                               std::format("generic receiver '{}' expects {} type parameter(s), got {}",
                                                           st_name, git->second->type_params.size(), param_names.size()));
                        } else {
                            res.packages[0].generic_struct_methods[st_name].push_back(fn);
                        }
                    } else if (auto eit = res.packages[0].generic_enums.find(st_name);
                               eit != res.packages[0].generic_enums.end()) {
                        if (param_names.size() != eit->second->type_params.size()) {
                            diag_.report_error(fn->receiver->span,
                                               std::format("generic receiver '{}' expects {} type parameter(s), got {}",
                                                           st_name, eit->second->type_params.size(), param_names.size()));
                        } else {
                            res.packages[0].generic_enum_methods[st_name].push_back(fn);
                        }
                    } else {
                        diag_.report_error(fn->receiver->span,
                                           std::format("cannot define generic receiver method on unknown or non-generic type '{}'", st_name));
                    }
                }
            }
        }
    }

    declare_early_consts({&file}, {nullptr}, res);
    // Array lengths in declarations can name the package's constants.
    std::optional<PackageScopeGuard> early_scope;
    early_scope.emplace(*this, 0, res);
    defer_mono_enum_finalize_ = true;
    for (const auto& [en, ty] : enum_decls) {
        resolve_enum_decl(*en, ty, res);
    }
    defer_mono_enum_finalize_ = false;
    for (const auto& decl : file.decls) {
        if (const auto* ta = std::get_if<TypeAliasDecl>(&decl.node)) {
            if (dropped_type_decls.contains(ta) || !ta->type_params.empty()) continue;
            if (res.packages[0].type_aliases.contains(ta->name)) {
                (void)resolve_type_alias(0, ta, ta->span, res);
            }
        }
    }

    // Pass 1b (Part 2): Resolve non-generic struct fields and interface methods
    for (const auto& decl : file.decls) {
        if (const auto* st = std::get_if<StructDecl>(&decl.node)) {
            if (dropped_type_decls.contains(st)) continue;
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
            if (dropped_type_decls.contains(iface)) continue;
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

    finalize_payload_enums(res);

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
                if (!base->can_have_methods()) {
                    diag_.report_error(fn->receiver->span,
                                       "method receiver must be a struct, enum, or pointer to one");
                    continue;
                }
                if (base->is_user_struct() && base->struct_info->field_map.contains(fn->name)) {
                    diag_.report_error(fn->span, std::format("method '{}' conflicts with field of struct '{}'",
                                                             fn->name, base->name));
                    continue;
                }
                if (base->is_enum() && base->enum_info->variant_map.contains(fn->name)) {
                    diag_.report_error(fn->span, std::format("method '{}' conflicts with variant of enum '{}'",
                                                             fn->name, base->name));
                    continue;
                }
                auto& methods = base->is_enum() ? base->enum_info->methods : base->struct_info->methods;
                if (methods.contains(fn->name) || generic_methods_.contains({base, fn->name})) {
                    diag_.report_error(fn->span, std::format("duplicate method '{}' on {} '{}'",
                                                             fn->name, base->is_enum() ? "enum" : "struct", base->name));
                    continue;
                }
                if (!fn->type_params.empty()) {
                    generic_methods_.emplace(std::make_pair(base, fn->name),
                                             GenericMethodTemplate{fn, 0, {}});
                    continue;
                }
                methods.emplace(fn->name, fn);
                FuncSig sig;
                sig.pkg_id = 0;
                sig.decl = fn;
                sig.name = fn->name;
                sig.is_public = fn->is_public;
                sig.is_extern = fn->is_extern;
                sig.receiver_type = recv_ty;
                for (const auto& p : fn->params) {
                    sig.params.push_back(resolve_param_type(p, res));
                }
                sig.return_type = fn->return_type ? resolve_type_expr(fn->return_type.get(), res) : res.types.void_t();
                validate_func_params_and_intrinsic(diag_, res.packages[0], *fn, sig);
                res.func_sigs.emplace(fn, std::move(sig));
            } else {
                claim_top_name(fn->name, fn->span);
                if (!fn->type_params.empty()) {
                    if (fn->is_intrinsic && !classify_intrinsic(res.packages[0], *fn)) {
                        diag_.report_error(fn->span, std::format("unknown compiler intrinsic '{}'", fn->name));
                    }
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
                    sig.params.push_back(resolve_param_type(p, res));
                }
                sig.return_type = fn->return_type ? resolve_type_expr(fn->return_type.get(), res) : res.types.void_t();
                validate_func_params_and_intrinsic(diag_, res.packages[0], *fn, sig);
                res.func_sigs.emplace(fn, std::move(sig));
            }
        }
    }

    early_scope.reset();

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
            const Type* type = f.type;
            while (type && type->is_array()) type = type->elem;
            if (type && type->is_struct() && !self(self, type->struct_info, span)) return false;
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
    check_globals(file, res.packages[0], res);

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
        } else if (const auto* fn = std::get_if<FuncDecl>(&decl.node)) {
            check_func_hints(*fn, res);
        }
    }

    for (const auto& decl : file.decls) {
        if (const auto* fn = std::get_if<FuncDecl>(&decl.node)) {
            if (!fn->is_extern && !fn->is_intrinsic && res.func_sigs.contains(fn)) {
                check_function(*fn, res);
            }
            check_runtime_mode(*fn, res);
        }
    }
    pop_scope();

    drain_mono_worklist(res);
    if (!diag_.has_errors()) {
        check_untraced_types();
    }

    if (auto it = res.packages[0].funcs.find("main"); it != res.packages[0].funcs.end()) {
        check_entry_main(*it->second, res);
    } else if (auto git = res.packages[0].generic_funcs.find("main"); git != res.packages[0].generic_funcs.end()) {
        diag_.report_error(git->second->span, "fn main cannot be generic");
    }

    if (diag_.has_errors()) {
        return std::unexpected("typecheck failed");
    }
    restrict_spawn_to_reachable(res, {&file}, {false});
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
    const_value_scopes_.clear();
    comptime_field_scopes_.clear();
    struct_decl_infos_.clear();
    pkg_global_scopes_.assign(prog.packages.size(), {});
    func_frames_.clear();
    type_param_scopes_.clear();
    mono_struct_cache_.clear();
    mono_iface_cache_.clear();
    mono_enum_cache_.clear();
    mono_func_cache_.clear();
    generic_methods_.clear();
    mono_worklist_.clear();
    untraced_checks_.clear();
    bit_cast_checks_.clear();
    large_locals_.clear();
    unsafe_use_site_.reset();
    mono_counter_ = 0;
    unfinished_payload_enums_.clear();
    defer_mono_enum_finalize_ = false;
    enum_inst_depth_ = 0;
    suppress_use_ident_ = nullptr;

    // Packages are already in topological order (dependencies first).
    for (const auto& pkg : prog.packages) {
        for (const auto& file : pkg.files) {
            res.source_paths.emplace(file.path, file.source_path.empty() ? file.path : file.source_path);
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
    if (!diag_.has_errors()) {
        check_untraced_types();
    }

    if (!diag_.has_errors()) {
        std::vector<const File*> files;
        std::vector<bool> file_is_runtime;
        for (const auto& pkg : prog.packages) {
            for (const auto& file : pkg.files) {
                files.push_back(&file.ast);
                file_is_runtime.push_back(pkg.std_package_path == "runtime");
            }
        }
        restrict_spawn_to_reachable(res, files, file_is_runtime);
    }
    return res;
}

} // namespace baf_lang
