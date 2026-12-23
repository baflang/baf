#include "sema/typechecker_internal.hpp"

#include <format>
#include <limits>
#include <algorithm>
#include <unordered_map>
#include <unordered_set>

namespace baf_lang {

namespace {

// A variant value held as a signed 128-bit quantity, so that every value of
// every backing type, and the overflow of `previous + 1`, can be compared.
using Wide = __int128;

// std::hash<__int128> exists only in GNU modes of some standard libraries.
struct WideHash {
    size_t operator()(Wide v) const noexcept {
        const auto u = static_cast<unsigned __int128>(v);
        return std::hash<uint64_t>{}(static_cast<uint64_t>(u) ^ static_cast<uint64_t>(u >> 64) * 0x9e3779b97f4a7c15ULL);
    }
};

Wide wide_of(const ConstVal& v) {
    return v.type->is_signed() ? static_cast<Wide>(v.i64_val) : static_cast<Wide>(v.u64_val);
}

Wide min_of(const Type* ty) {
    if (!ty->is_signed()) return 0;
    return -(static_cast<Wide>(1) << (ty->bit_width() - 1));
}

Wide max_of(const Type* ty) {
    if (ty->is_signed()) return (static_cast<Wide>(1) << (ty->bit_width() - 1)) - 1;
    return (static_cast<Wide>(1) << ty->bit_width()) - 1;
}

std::string wide_str(Wide v) {
    if (v < 0) return "-" + std::to_string(static_cast<uint64_t>(-v));
    return std::to_string(static_cast<uint64_t>(v));
}

} // namespace

bool Type::is_comparable() const noexcept {
    if (is_bool() || is_numeric() || is_string() || is_pointer()) {
        return true;
    }
    if (!is_payload_enum() && !is_array()) {
        return false;
    }
    std::unordered_set<const Type*> visiting;
    auto check = [&](auto& self, const Type* t) -> bool {
        if (t == nullptr) return false;
        if (t->is_bool() || t->is_numeric() || t->is_string() || t->is_pointer()) {
            return true;
        }
        if (t->is_array()) {
            return self(self, t->elem);
        }
        if (!t->is_payload_enum()) return false;
        if (!visiting.insert(t).second) return true;
        for (const auto& v : t->enum_info->variants) {
            if (v.payload != nullptr && !self(self, v.payload)) {
                visiting.erase(t);
                return false;
            }
        }
        visiting.erase(t);
        return true;
    };
    return check(check, this);
}

Type* TypeChecker::register_enum_decl(const EnumDecl& en, size_t pkg_id, PackageSema& p_sema, SemaResult& res) {
    if (res.types.lookup_builtin(en.name) != nullptr) {
        diag_.report_error(en.span, std::format("cannot shadow builtin type '{}'", en.name));
        return nullptr;
    }
    Type* ty = res.types.make_enum(pkg_id, en.name, en.is_public);
    p_sema.named_enums.emplace(en.name, ty);
    return ty;
}

void TypeChecker::resolve_enum_decl(const EnumDecl& en, Type* ty, SemaResult& res) {
    EnumInfo& info = *ty->enum_info;
    if (std::ranges::any_of(en.variants, [](const EnumVariant& v) { return v.payload != nullptr; })) {
        resolve_payload_enum_decl(en, ty, res);
        return;
    }
    const Type* backing = nullptr;
    if (en.backing) {
        backing = resolve_type_expr(en.backing.get(), res);
        if (backing == nullptr) return;
        if (!backing->is_plain_integer()) {
            diag_.report_error(en.backing->span,
                               std::format("enum '{}' must be backed by an integer type, not '{}'", en.name, backing->name));
            return;
        }
    }
    if (en.variants.empty()) {
        diag_.report_error(en.span, std::format("enum '{}' has no variants", en.name));
        return;
    }

    std::vector<Wide> values;
    std::unordered_map<std::string, SourceSpan> seen_names;
    std::unordered_map<Wide, std::string, WideHash> seen_values;
    Wide next = 0;
    bool ok = true;
    for (const auto& v : en.variants) {
        Wide value = next;
        if (v.value) {
            auto cv = eval_const_expr(v.value.get(), backing, res, true);
            if (!cv) {
                ok = false;
                continue;
            }
            if (cv->type == nullptr || !cv->type->is_plain_integer()) {
                diag_.report_error(v.value->span,
                                   std::format("enum variant value must be an integer constant, got '{}'",
                                               cv->type ? cv->type->name : "<err>"));
                ok = false;
                continue;
            }
            value = wide_of(*cv);
            // A literal typed by the backing type wraps; check the value as written.
            if (const auto* lit = std::get_if<IntLitExpr>(&v.value->node)) {
                value = static_cast<Wide>(lit->value);
            } else if (const auto* un = std::get_if<UnaryExpr>(&v.value->node);
                       un && un->op == TokenKind::Minus && std::holds_alternative<IntLitExpr>(un->operand->node)) {
                value = -static_cast<Wide>(std::get<IntLitExpr>(un->operand->node).value);
            }
        }
        if (backing != nullptr && (value < min_of(backing) || value > max_of(backing))) {
            diag_.report_error(v.span, std::format("value {} of variant '{}' does not fit '{}'",
                                                   wide_str(value), v.name, backing->name));
            ok = false;
        } else if (value < std::numeric_limits<int64_t>::min() ||
                   value > static_cast<Wide>(std::numeric_limits<uint64_t>::max())) {
            diag_.report_error(v.span, std::format("value {} of variant '{}' does not fit any integer type",
                                                   wide_str(value), v.name));
            ok = false;
        }
        if (auto [it, inserted] = seen_names.emplace(v.name, v.span); !inserted) {
            diag_.report_error(v.span, std::format("duplicate variant '{}' in enum '{}'", v.name, en.name));
            ok = false;
        }
        if (auto [it, inserted] = seen_values.emplace(value, v.name); !inserted) {
            diag_.report_error(v.span, std::format("variants '{}' and '{}' of enum '{}' have the same value {}",
                                                   it->second, v.name, en.name, wide_str(value)));
            ok = false;
        }
        values.push_back(value);
        next = value + 1;
    }
    if (!ok) return;
    if (!seen_values.contains(0)) {
        diag_.report_error(en.span, std::format("enum '{}' needs a variant with the value 0, its zero value", en.name));
        return;
    }

    if (backing == nullptr) {
        Wide lo = 0;
        Wide hi = 0;
        for (Wide v : values) {
            lo = std::min(lo, v);
            hi = std::max(hi, v);
        }
        const Type* candidates[] = {
            res.types.u8_t(), res.types.u16_t(), res.types.u32_t(), res.types.u64_t(),
            res.types.i8_t(), res.types.i16_t(), res.types.i32_t(), res.types.i64_t(),
        };
        for (const Type* c : candidates) {
            if ((lo < 0) != c->is_signed()) continue;
            if (lo >= min_of(c) && hi <= max_of(c)) {
                backing = c;
                break;
            }
        }
        if (backing == nullptr) {
            diag_.report_error(en.span, std::format("the values of enum '{}' do not fit one integer type", en.name));
            return;
        }
    }

    ty->kind = backing->kind;
    info.backing = backing;
    for (size_t i = 0; i < en.variants.size(); ++i) {
        EnumVariantInfo vi;
        vi.name = en.variants[i].name;
        if (backing->is_signed()) {
            vi.i64_val = static_cast<int64_t>(values[i]);
        } else {
            vi.u64_val = static_cast<uint64_t>(values[i]);
        }
        info.variant_map.emplace(vi.name, info.variants.size());
        info.variants.push_back(std::move(vi));
    }
}

ConstVal TypeChecker::enum_variant_const(const Type* enum_ty, size_t index) const {
    const EnumInfo& info = *enum_ty->enum_info;
    const EnumVariantInfo& vi = info.variants[index];
    ConstVal cv;
    cv.type = enum_ty;
    if (info.has_payloads) {
        // The tag, then zero for every slot: a unit variant, or the pattern of a payload variant.
        ConstVal tag;
        tag.type = info.backing;
        tag.u64_val = vi.u64_val;
        cv.struct_fields.push_back(std::move(tag));
        for (size_t i = 1; i < enum_ty->struct_info->fields.size(); ++i) {
            cv.struct_fields.push_back(make_zero_const_val(enum_ty->struct_info->fields[i].type));
        }
        return cv;
    }
    cv.i64_val = vi.i64_val;
    cv.u64_val = vi.u64_val;
    return cv;
}

std::optional<size_t> TypeChecker::enum_variant_index(const ConstVal& value) const {
    if (value.type == nullptr || !value.type->is_enum()) return std::nullopt;
    const auto& variants = value.type->enum_info->variants;
    if (value.type->is_payload_enum()) {
        if (value.struct_fields.empty()) return std::nullopt;
        const uint64_t tag = value.struct_fields[0].u64_val;
        return tag < variants.size() ? std::optional<size_t>(tag) : std::nullopt;
    }
    const bool is_signed = value.type->is_signed();
    for (size_t i = 0; i < variants.size(); ++i) {
        if (is_signed ? variants[i].i64_val == value.i64_val : variants[i].u64_val == value.u64_val) {
            return i;
        }
    }
    return std::nullopt;
}

void TypeChecker::resolve_payload_enum_decl(const EnumDecl& en, Type* ty, SemaResult& res) {
    EnumInfo& info = *ty->enum_info;
    bool ok = true;
    if (en.backing) {
        diag_.report_error(en.backing->span,
                           std::format("enum '{}' has payloads, so it cannot name a backing type", en.name));
        ok = false;
    }
    std::unordered_map<std::string, SourceSpan> seen_names;
    std::vector<const Type*> payloads;
    for (const auto& v : en.variants) {
        if (v.value) {
            diag_.report_error(v.value->span,
                               std::format("enum '{}' has payloads, so its variants cannot have values", en.name));
            ok = false;
        }
        if (auto [it, inserted] = seen_names.emplace(v.name, v.span); !inserted) {
            diag_.report_error(v.span, std::format("duplicate variant '{}' in enum '{}'", v.name, en.name));
            ok = false;
        }
        const Type* payload = nullptr;
        if (v.payload) {
            payload = resolve_type_expr(v.payload.get(), res);
            if (payload == nullptr) {
                ok = false;
            } else if (payload->is_void() || payload->is_tuple() || payload->is_nil()) {
                diag_.report_error(v.payload->span, std::format("a variant cannot carry '{}'", payload->name));
                ok = false;
            }
        }
        payloads.push_back(payload);
    }
    if (!ok) return;

    const uint64_t n = en.variants.size();
    info.backing = n <= 256 ? res.types.u8_t() : n <= 65536 ? res.types.u16_t() : res.types.u32_t();
    info.has_payloads = true;
    for (size_t i = 0; i < n; ++i) {
        EnumVariantInfo vi;
        vi.name = en.variants[i].name;
        vi.u64_val = i;
        vi.payload = payloads[i];
        info.variant_map.emplace(vi.name, i);
        info.variants.push_back(std::move(vi));
    }
    res.types.make_enum_struct(ty);
    unfinished_payload_enums_.emplace_back(ty, &en);
}

namespace {

// Appends the enums with payloads that a value of type ty holds in place, not behind a reference.
void enums_held_in_place(const Type* ty, std::vector<const Type*>& out, std::unordered_set<const Type*>& seen) {
    if (ty == nullptr || !seen.insert(ty).second) return;
    if (ty->is_array()) {
        enums_held_in_place(ty->elem, out, seen);
    } else if (ty->is_payload_enum()) {
        out.push_back(ty);
    } else if (ty->is_struct()) {
        for (const auto& f : ty->struct_info->fields) enums_held_in_place(f.type, out, seen);
    }
}

} // namespace

void TypeChecker::finalize_payload_enums(SemaResult& res) {
    std::unordered_map<const Type*, const EnumDecl*> decls;
    for (const auto& [ty, decl] : unfinished_payload_enums_) decls.emplace(ty, decl);
    // 1 while being finalized, 2 once done.
    std::unordered_map<const Type*, int> state;
    auto finalize = [&](auto& self, Type* ty) -> bool {
        int& st = state[ty];
        if (st == 2) return true;
        const EnumDecl* decl = decls.at(ty);
        if (st == 1) {
            diag_.report_error(decl->span, std::format("invalid recursive enum '{}': a variant holds it in place; "
                                                       "use a pointer, slice or map", ty->name));
            return false;
        }
        st = 1;
        EnumInfo& info = *ty->enum_info;
        for (const auto& v : info.variants) {
            std::vector<const Type*> held;
            std::unordered_set<const Type*> seen;
            enums_held_in_place(v.payload, held, seen);
            for (const Type* e : held) {
                if (!decls.contains(e)) continue; // finished with its own package
                if (!self(self, const_cast<Type*>(e))) {
                    return false;
                }
            }
        }
        uint64_t ptr_slots = 0;
        uint64_t scalar_slots = 0;
        for (const auto& v : info.variants) {
            if (v.payload == nullptr) continue;
            const auto words = sema_detail::payload_words(v.payload);
            const auto ptrs = static_cast<uint64_t>(std::ranges::count(words, true));
            ptr_slots = std::max(ptr_slots, ptrs);
            scalar_slots = std::max(scalar_slots, words.size() - ptrs);
        }
        info.ptr_slots = ptr_slots;
        info.scalar_slots = scalar_slots;
        StructInfo& sinfo = *ty->struct_info;
        auto add_field = [&](std::string name, const Type* fty) {
            const size_t idx = sinfo.fields.size();
            sinfo.field_map.emplace(name, idx);
            sinfo.fields.push_back(StructFieldInfo{std::move(name), fty, false, idx, {}});
        };
        add_field("tag", info.backing);
        for (uint64_t i = 0; i < ptr_slots; ++i) add_field(std::format("p{}", i), res.types.ptr_to(res.types.u8_t()));
        for (uint64_t i = 0; i < scalar_slots; ++i) add_field(std::format("s{}", i), res.types.u64_t());
        st = 2;
        return true;
    };
    for (const auto& [ty, decl] : unfinished_payload_enums_) {
        finalize(finalize, ty);
    }
    unfinished_payload_enums_.clear();
}

std::vector<bool> sema_detail::payload_words(const Type* ty) {
    // The offsets of traced words, as the collector's descriptors give them.
    std::vector<uint64_t> offsets;
    auto collect = [&](auto& self, const Type* t, uint64_t base) -> void {
        if (t->is_pointer() || t->is_map() || t->is_slice() || t->is_string()) {
            offsets.push_back(base);
        } else if (t->is_func() || t->is_interface() || t->is_any()) {
            offsets.push_back(base + 8);
        } else if (t->is_array()) {
            if (traced_ref_count(t->elem) == 0) return;
            const uint64_t stride = layout_of(t->elem).size;
            for (uint64_t i = 0; i < t->array_len; ++i) self(self, t->elem, base + i * stride);
        } else if (t->is_struct()) {
            const StructInfo& info = *t->struct_info;
            uint64_t off = 0;
            for (const auto& f : info.fields) {
                const TypeLayout fl = layout_of(f.type);
                const uint64_t align = info.is_packed ? 1 : fl.align;
                off = (off + align - 1) / align * align;
                self(self, f.type, base + off);
                off += fl.size;
            }
        }
    };
    collect(collect, ty, 0);
    std::vector<bool> words((layout_of(ty).size + 7) / 8, false);
    for (uint64_t off : offsets) {
        words[off / 8] = true;
    }
    return words;
}

std::optional<const Type*> TypeChecker::try_check_enum_construct(const CallExpr& call, const Expr* call_expr,
                                                                 const Type* hint, SemaResult& res) {
    const Expr* callee = call.callee.get();
    const bool dot = std::holds_alternative<DotIdentExpr>(callee->node);
    if (!dot) {
        const auto* fe = std::get_if<FieldExpr>(&callee->node);
        if (fe == nullptr) return std::nullopt;
        if (const auto* gi = std::get_if<GenericInstExpr>(&fe->base->node)) {
            auto opt = try_resolve_enum_generic_inst(*gi, res);
            if (!opt) return std::nullopt;
            if (*opt == nullptr) return nullptr;
        } else if (lookup_enum_type_expr(fe->base.get(), res) == nullptr) {
            return std::nullopt;
        }
    }
    for (const auto& arg : call.args) {
        if (call.args.size() != 1) check_expr(arg.get(), res);
    }
    auto ety = try_check_enum_variant(callee, hint, res, true, true);
    if (!ety || *ety == nullptr) return nullptr;
    const Type* enum_ty = *ety;
    const EnumInfo& info = *enum_ty->enum_info;
    const size_t index = *enum_variant_index(res.comptime_expr_values.at(callee));
    const EnumVariantInfo& variant = info.variants[index];
    if (variant.payload == nullptr) {
        diag_.report_error(call_expr->span, std::format("variant '{}' of enum '{}' has no payload; write `{}.{}`",
                                                        variant.name, info.name, info.name, variant.name));
        return nullptr;
    }
    if (call.args.size() != 1 || call.spread) {
        diag_.report_error(call_expr->span, std::format("variant '{}' of enum '{}' takes 1 payload, got {}",
                                                        variant.name, info.name, call.args.size()));
        return nullptr;
    }
    const Expr* arg = call.args[0].get();
    const Type* arg_ty = check_expr(arg, res, variant.payload);
    if (arg_ty == nullptr) return nullptr;
    if (!is_assignable(variant.payload, arg, res)) {
        diag_.report_error(arg->span, std::format("cannot use '{}' as the payload of '{}.{}', which is '{}'",
                                                  arg_ty->name, info.name, variant.name, variant.payload->name));
        return nullptr;
    }
    ResolvedCall rc{ResolvedCall::Kind::EnumConstruct, nullptr, false, false, enum_ty};
    rc.iface_method_index = index;
    res.calls[&call] = rc;
    return enum_ty;
}

const Type* TypeChecker::instantiate_generic_enum(size_t pkg_id, const std::string& name,
                                                  const std::vector<const Type*>& type_args,
                                                  SourceSpan span, SemaResult& res) {
    const PackageSema& pkg_sema = res.packages[pkg_id];
    auto tmpl_it = pkg_sema.generic_enums.find(name);
    if (tmpl_it == pkg_sema.generic_enums.end()) {
        return nullptr;
    }
    const EnumDecl* tmpl = tmpl_it->second;
    if (type_args.size() != tmpl->type_params.size()) {
        diag_.report_error(span, std::format("generic enum '{}' expects {} type argument(s), got {}",
                                             name, tmpl->type_params.size(), type_args.size()));
        return nullptr;
    }
    if (!check_type_param_constraints(pkg_id, tmpl, tmpl->type_params, type_args, span, res)) {
        return nullptr;
    }

    auto key = std::make_tuple(pkg_id, name, type_args);
    if (auto cit = mono_enum_cache_.find(key); cit != mono_enum_cache_.end()) {
        return cit->second;
    }

    std::string inst_name = name + "<";
    for (size_t i = 0; i < type_args.size(); ++i) {
        if (i > 0) inst_name += ", ";
        inst_name += type_args[i] ? type_args[i]->name : "<err>";
    }
    inst_name.push_back('>');

    Type* concrete = res.types.make_enum(pkg_id, std::move(inst_name), tmpl->is_public);
    concrete->enum_info->generic_template_pkg = pkg_id;
    concrete->enum_info->generic_template_name = name;
    concrete->enum_info->generic_type_args = type_args;
    mono_enum_cache_.emplace(std::move(key), concrete);

    const std::unordered_map<std::string, size_t>* tmpl_imports = nullptr;
    if (auto iit = pkg_sema.decl_file_imports.find(tmpl); iit != pkg_sema.decl_file_imports.end()) {
        tmpl_imports = iit->second;
    }

    ++enum_inst_depth_;
    {
        DiagnosticEngine::FileScope file_scope(diag_, declaration_file(tmpl));
        sema_detail::ContextGuard guard(
            current_pkg_id_, pkg_id, current_file_imports_, tmpl_imports, type_param_scopes_);
        std::unordered_map<std::string, const Type*> bindings;
        for (size_t i = 0; i < tmpl->type_params.size(); ++i) {
            bindings.emplace(tmpl->type_params[i].name, type_args[i]);
        }
        type_param_scopes_.push_back(bindings);
        PackageScopeGuard scope_guard(*this, pkg_id, res);
        resolve_enum_decl(*tmpl, concrete, res);
        if (!tmpl->attrs.empty()) {
            add_instance_attrs({.enum_decl = tmpl, .type = concrete, .pkg_id = pkg_id, .file_imports = tmpl_imports,
                                .type_bindings = std::move(bindings)}, res);
        }
    }
    if (concrete->is_payload_enum()) {
        res.mono_enums.push_back(MonoStructEntry{pkg_id, concrete});
    }
    --enum_inst_depth_;
    if (enum_inst_depth_ == 0 && !defer_mono_enum_finalize_ && !unfinished_payload_enums_.empty()) {
        finalize_payload_enums(res);
    }

    auto mit = pkg_sema.generic_enum_methods.find(name);
    if (mit != pkg_sema.generic_enum_methods.end()) {
        for (const FuncDecl* m : mit->second) {
            if (concrete->enum_info->variant_map.contains(m->name)) {
                diag_.report_error(m->span, std::format("method '{}' conflicts with variant of enum '{}'",
                                                         m->name, name));
                continue;
            }
            std::string recv_name;
            std::vector<std::string> recv_param_names;
            bool recv_is_ptr = false;
            sema_detail::extract_generic_receiver(*m->receiver, recv_name, recv_param_names, recv_is_ptr);
            std::unordered_map<std::string, const Type*> recv_bindings;
            for (size_t i = 0; i < recv_param_names.size() && i < type_args.size(); ++i) {
                recv_bindings.emplace(recv_param_names[i], type_args[i]);
            }
            const std::unordered_map<std::string, size_t>* m_imports = nullptr;
            if (auto miit = pkg_sema.decl_file_imports.find(m); miit != pkg_sema.decl_file_imports.end()) {
                m_imports = miit->second;
            }
            if (m->type_params.empty()) {
                if (concrete->enum_info->methods.contains(m->name)) {
                    diag_.report_error(m->span, std::format("duplicate method '{}' on enum '{}'",
                                                             m->name, name));
                    continue;
                }
                const FuncDecl* inst_m = instantiate_generic_func(
                    m, pkg_id, m_imports, std::move(recv_bindings), type_args,
                    concrete->enum_info->name, span, res);
                concrete->enum_info->methods.emplace(m->name, inst_m);
            } else {
                auto key_gm = std::make_pair(static_cast<const Type*>(concrete), m->name);
                if (generic_methods_.contains(key_gm) || concrete->enum_info->methods.contains(m->name)) {
                    diag_.report_error(m->span, std::format("duplicate method '{}' on enum '{}'",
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

std::optional<const Type*> TypeChecker::try_resolve_enum_generic_inst(const GenericInstExpr& gi, SemaResult& res) {
    size_t pkg_id = current_pkg_id_;
    const std::string* name = nullptr;
    bool is_dep = false;
    std::string pkg_alias;
    if (const auto* id = std::get_if<IdentExpr>(&gi.target->node)) {
        if (lookup_var(id->name).has_value() || lookup_comptime_field(id->name).has_value()) {
            return std::nullopt;
        }
        name = &id->name;
    } else if (const auto* fe = std::get_if<FieldExpr>(&gi.target->node)) {
        const auto* pkg = std::get_if<IdentExpr>(&fe->base->node);
        if (pkg == nullptr || lookup_var(pkg->name).has_value() || lookup_comptime_field(pkg->name).has_value()) {
            return std::nullopt;
        }
        auto dep_id = lookup_import(pkg->name);
        if (!dep_id) return std::nullopt;
        pkg_id = *dep_id;
        pkg_alias = pkg->name;
        name = &fe->field;
        is_dep = true;
    } else {
        return std::nullopt;
    }

    const PackageSema& pkg = res.packages[pkg_id];
    auto resolve_targs = [&](std::vector<const Type*>& out) -> bool {
        out.reserve(gi.type_args.size());
        for (const auto& ta : gi.type_args) {
            const Type* rt = resolve_type_expr(ta.get(), res);
            if (!rt) return false;
            out.push_back(rt);
        }
        return true;
    };

    if (auto it = pkg.generic_enums.find(*name); it != pkg.generic_enums.end()) {
        if (is_dep && !it->second->is_public) {
            diag_.report_error(gi.target->span,
                               std::format("cannot access private enum '{}.{}'", pkg_alias, *name));
            return nullptr;
        }
        std::vector<const Type*> targs;
        if (!resolve_targs(targs)) return nullptr;
        return instantiate_generic_enum(pkg_id, *name, targs, gi.target->span, res);
    }
    if (auto it = pkg.generic_type_aliases.find(*name); it != pkg.generic_type_aliases.end()) {
        if (is_dep && !it->second->is_public) return std::nullopt;
        std::vector<const Type*> targs;
        if (!resolve_targs(targs)) return std::nullopt;
        const Type* aliased = instantiate_generic_alias(pkg_id, *name, targs, gi.target->span, res);
        if (aliased != nullptr && aliased->is_enum()) {
            return aliased;
        }
    }
    return std::nullopt;
}

const Type* TypeChecker::lookup_enum_type_expr(const Expr* e, SemaResult& res) {
    const auto resolve_alias_enum = [&](const TypeAliasDecl* ta) -> const Type* {
        if (auto it = resolved_type_aliases_.find(ta); it != resolved_type_aliases_.end() &&
                                                         it->second != nullptr && it->second->is_enum()) {
            return it->second;
        }
        return nullptr;
    };
    if (const auto* gi = std::get_if<GenericInstExpr>(&e->node)) {
        if (auto res_opt = try_resolve_enum_generic_inst(*gi, res)) {
            return *res_opt;
        }
        return nullptr;
    }
    if (const auto* id = std::get_if<IdentExpr>(&e->node)) {
        if (lookup_var(id->name).has_value() || lookup_comptime_field(id->name).has_value()) return nullptr;
        const PackageSema& cur = res.packages[current_pkg_id_];
        if (auto it = cur.named_enums.find(id->name); it != cur.named_enums.end()) return it->second;
        if (auto it = cur.type_aliases.find(id->name); it != cur.type_aliases.end()) {
            return resolve_alias_enum(it->second);
        }
        return nullptr;
    }
    if (const auto* fe = std::get_if<FieldExpr>(&e->node)) {
        const auto* pkg = std::get_if<IdentExpr>(&fe->base->node);
        if (pkg == nullptr || lookup_var(pkg->name).has_value()) return nullptr;
        auto dep_id = lookup_import(pkg->name);
        if (!dep_id) return nullptr;
        const PackageSema& dep = res.packages[*dep_id];
        if (auto it = dep.named_enums.find(fe->field); it != dep.named_enums.end()) return it->second;
        if (auto it = dep.type_aliases.find(fe->field); it != dep.type_aliases.end() && it->second->is_public) {
            return resolve_alias_enum(it->second);
        }
    }
    return nullptr;
}

std::optional<const Type*> TypeChecker::try_check_enum_variant(const Expr* e, const Type* hint, SemaResult& res,
                                                               bool report_error, bool pattern) {
    const Type* enum_ty = nullptr;
    const std::string* name = nullptr;
    if (const auto* dot = std::get_if<DotIdentExpr>(&e->node)) {
        name = &dot->name;
        if (hint == nullptr || !hint->is_enum()) {
            if (report_error) {
                diag_.report_error(e->span,
                                   hint != nullptr
                                       ? std::format("cannot use '.{}' where '{}' is expected; '.name' names a variant of an enum", dot->name, hint->name)
                                       : std::format("cannot infer the enum type of '.{}'; write `Enum.{}`", dot->name, dot->name));
            }
            res.expr_types[e] = nullptr;
            return nullptr;
        }
        enum_ty = hint;
    } else if (const auto* fe = std::get_if<FieldExpr>(&e->node)) {
        if (const auto* gi = std::get_if<GenericInstExpr>(&fe->base->node)) {
            auto opt = try_resolve_enum_generic_inst(*gi, res);
            if (!opt) return std::nullopt;
            if (*opt == nullptr) {
                res.expr_types[e] = nullptr;
                return nullptr;
            }
            enum_ty = *opt;
        } else {
            enum_ty = lookup_enum_type_expr(fe->base.get(), res);
            if (enum_ty == nullptr) return std::nullopt;
        }
        name = &fe->field;
        const EnumInfo& info = *enum_ty->enum_info;
        if (info.owner_pkg_id != current_pkg_id_ && !info.is_public) {
            if (report_error) {
                diag_.report_error(e->span, std::format("cannot access private enum '{}'", info.name));
            }
            res.expr_types[e] = nullptr;
            return nullptr;
        }
    } else {
        return std::nullopt;
    }

    const EnumInfo& info = *enum_ty->enum_info;
    auto it = info.variant_map.find(*name);
    if (it == info.variant_map.end()) {
        // An enum whose declaration had errors has no variants; that was reported.
        if (report_error && !info.variants.empty()) {
            diag_.report_error(e->span, std::format("enum '{}' has no variant '{}'", info.name, *name));
        }
        res.expr_types[e] = nullptr;
        return nullptr;
    }
    if (info.variants[it->second].payload != nullptr && !pattern) {
        if (report_error) {
            diag_.report_error(e->span, std::format("variant '{}' of enum '{}' carries a '{}'; write `{}.{}(value)`",
                                                    *name, info.name, info.variants[it->second].payload->name,
                                                    info.name, *name));
        }
        res.expr_types[e] = nullptr;
        return nullptr;
    }
    res.comptime_expr_values[e] = enum_variant_const(enum_ty, it->second);
    res.expr_types[e] = enum_ty;
    return enum_ty;
}

void TypeChecker::check_enum_switch(const SwitchStmt& sw, const Stmt& stmt, const Type* tag_ty, bool seen_default,
                                    SemaResult& res) {
    const EnumInfo& info = *tag_ty->enum_info;
    std::vector<bool> covered(info.variants.size(), false);
    for (const SwitchCase* sc : res.resolved_switch_cases[&stmt].cases) {
        for (const auto& ce : sc->exprs) {
            auto it = res.expr_types.find(ce.get());
            if (it == res.expr_types.end() || it->second != tag_ty) continue; // already reported
            auto cv = res.comptime_expr_values.find(ce.get());
            if (cv == res.comptime_expr_values.end()) {
                diag_.report_error(ce->span, std::format("a case in a switch on enum '{}' must be a variant", info.name));
                continue;
            }
            auto index = enum_variant_index(cv->second);
            if (!index) continue;
            if (covered[*index]) {
                diag_.report_error(ce->span, std::format("duplicate case '.{}' in switch on enum '{}'",
                                                         info.variants[*index].name, info.name));
                continue;
            }
            covered[*index] = true;
        }
    }
    if (seen_default) return;
    std::string missing;
    size_t count = 0;
    for (size_t i = 0; i < covered.size(); ++i) {
        if (covered[i]) continue;
        if (count++ > 0) missing += ", ";
        missing += "." + info.variants[i].name;
    }
    if (count == 0) {
        res.exhaustive_switches.insert(&stmt);
        return;
    }
    diag_.report_error(sw.tag->span,
                       std::format("switch on enum '{}' does not handle {} {}; add {} or a 'default' case",
                                   info.name, count == 1 ? "variant" : "variants", missing,
                                   count == 1 ? "a case" : "cases"));
}

} // namespace baf_lang

namespace baf_lang {

const Type* TypeChecker::check_enum_conversion(const CallExpr& call, const Expr* call_expr, const Type* enum_ty,
                                               SemaResult& res) {
    const EnumInfo& info = *enum_ty->enum_info;
    if (info.has_payloads) {
        diag_.report_error(call_expr->span, std::format("cannot convert to enum '{}', whose variants carry payloads; "
                                                        "write `{}.name(...)`", info.name, info.name));
        return nullptr;
    }
    if (call.args.size() != 1) {
        diag_.report_error(call_expr->span, std::format("type conversion '{}' expects 1 argument", info.name));
        return nullptr;
    }
    const Expr* arg = call.args[0].get();
    const Type* arg_ty = check_expr(arg, res, enum_ty);
    if (arg_ty == nullptr) return nullptr;
    if (arg_ty == enum_ty) {
        if (auto cv = res.comptime_expr_values.find(arg); cv != res.comptime_expr_values.end()) {
            res.comptime_expr_values[call_expr] = cv->second;
        }
        res.calls[&call] = ResolvedCall{ResolvedCall::Kind::Conversion, nullptr, false, false, enum_ty};
        return enum_ty;
    }
    if (!arg_ty->is_plain_integer()) {
        diag_.report_error(call_expr->span, std::format("cannot convert '{}' to '{}'", arg_ty->name, info.name));
        return nullptr;
    }
    auto value = eval_const_expr(arg, nullptr, res, false);
    if (!value) {
        diag_.report_error(call_expr->span,
                           std::format("conversion to enum '{}' needs a constant, as it is checked when compiling",
                                       info.name));
        return nullptr;
    }
    // Compare as written, not as wrapped to the backing type.
    const bool neg = value->type->is_signed() && value->i64_val < 0;
    for (size_t i = 0; i < info.variants.size(); ++i) {
        const auto& v = info.variants[i];
        const bool v_neg = enum_ty->is_signed() && v.i64_val < 0;
        if (neg != v_neg) continue;
        const uint64_t a = value->type->is_signed() ? static_cast<uint64_t>(value->i64_val) : value->u64_val;
        const uint64_t b = enum_ty->is_signed() ? static_cast<uint64_t>(v.i64_val) : v.u64_val;
        if (a == b) {
            res.comptime_expr_values[call_expr] = enum_variant_const(enum_ty, i);
            res.calls[&call] = ResolvedCall{ResolvedCall::Kind::Conversion, nullptr, false, false, enum_ty};
            return enum_ty;
        }
    }
    diag_.report_error(call_expr->span, std::format("{} is not a variant of enum '{}'",
                                                    value->type->is_signed() ? std::to_string(value->i64_val)
                                                                             : std::to_string(value->u64_val),
                                                    info.name));
    return nullptr;
}

} // namespace baf_lang

namespace baf_lang {

void TypeChecker::check_enum_case(const SwitchCase& sc, const Type* tag_ty, SemaResult& res) {
    const EnumInfo& info = *tag_ty->enum_info;
    for (const auto& ce : sc.exprs) {
        if (auto ety = try_check_enum_variant(ce.get(), tag_ty, res, true, true)) {
            if (*ety != nullptr && *ety != tag_ty) {
                diag_.report_error(ce->span, std::format("case of enum '{}' in a switch on enum '{}'",
                                                         (*ety)->name, info.name));
                res.expr_types[ce.get()] = nullptr;
            }
            continue;
        }
        if (const auto* call = std::get_if<CallExpr>(&ce->node);
            call != nullptr && std::holds_alternative<DotIdentExpr>(call->callee->node)) {
            diag_.report_error(ce->span, sc.exprs.size() > 1
                                             ? std::string("a case that binds a payload must list only that variant")
                                             : std::format("a case matches a variant: write `.{0}` or `.{0}(name)`",
                                                           std::get<DotIdentExpr>(call->callee->node).name));
            continue;
        }
        if (const auto* fe = std::get_if<FieldExpr>(&ce->node)) {
            if (auto cty = try_check_comptime_field(*fe, ce.get(), res)) {
                res.expr_types[ce.get()] = *cty;
                if (*cty != nullptr && *cty != tag_ty) {
                    diag_.report_error(ce->span, std::format("case expression of type '{}' is incompatible with switch tag '{}'",
                                                             (*cty)->name, info.name));
                    res.expr_types[ce.get()] = nullptr;
                }
                continue;
            }
        }
        if (info.has_payloads) {
            diag_.report_error(ce->span, std::format("a case in a switch on enum '{}' must name a variant", info.name));
            continue;
        }
        // An enum without payloads also takes constants of its type, such as `Kind(4)`.
        const Type* ce_ty = check_expr(ce.get(), res, tag_ty);
        if (ce_ty != nullptr && !is_assignable(tag_ty, ce.get(), res)) {
            diag_.report_error(ce->span, std::format("case expression of type '{}' is incompatible with switch tag '{}'",
                                                     ce_ty->name, tag_ty->name));
        }
    }
    if (!sc.binds || sc.exprs.size() != 1 || sc.body.empty()) return;
    auto cv = res.comptime_expr_values.find(sc.exprs[0].get());
    if (cv == res.comptime_expr_values.end() || res.expr_types[sc.exprs[0].get()] != tag_ty) return;
    const size_t index = *enum_variant_index(cv->second);
    if (info.variants[index].payload == nullptr) {
        diag_.report_error(sc.exprs[0]->span, std::format("variant '{}' of enum '{}' has no payload to bind",
                                                          info.variants[index].name, info.name));
        return;
    }
    pending_enum_bindings_[sc.body.front().get()] = {tag_ty, index};
}

} // namespace baf_lang
