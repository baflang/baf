#include "sema/typechecker_internal.hpp"

#include <format>
#include <unordered_set>

namespace baf_lang {

void TypeChecker::shape_untyped_lit(const Expr* expr, const Type* hint) {
    if (!sema_detail::is_untyped_brace_lit(expr)) return;
    const bool want_slice = hint != nullptr && hint->is_slice();
    // Checking an expression again may bring another expected type, so this converts both ways.
    auto& node = const_cast<Expr*>(expr)->node;
    if (auto* st = std::get_if<StructLitExpr>(&node)) {
        if (!want_slice || (!st->fields.empty() && st->fields[0].name.has_value())) return;
        std::vector<std::unique_ptr<Expr>> elems;
        elems.reserve(st->fields.size());
        for (auto& f : st->fields) {
            elems.push_back(std::move(f.value));
        }
        node = SliceLitExpr{nullptr, std::move(elems)};
    } else if (auto* sl = std::get_if<SliceLitExpr>(&node); sl != nullptr && !want_slice) {
        std::vector<StructLitField> fields;
        fields.reserve(sl->elems.size());
        for (auto& el : sl->elems) {
            const SourceSpan span = el->span;
            fields.push_back(StructLitField{span, std::nullopt, std::move(el)});
        }
        node = StructLitExpr{"", "", {}, std::move(fields)};
    }
}

const Type* TypeChecker::check_struct_lit(const StructLitExpr& lit, SourceSpan span, SemaResult& res,
                                          const Type* hint) {
    const Type* st_ty = nullptr;
    // How the literal names its type in diagnostics: `pkg.Name` as written, or the inferred type.
    std::string written_name = lit.pkg_alias.empty() ? lit.type_name : lit.pkg_alias + "." + lit.type_name;
    std::vector<const Type*> resolved_targs;
    if (!lit.type_args.empty()) {
        resolved_targs.reserve(lit.type_args.size());
        for (const auto& ta : lit.type_args) {
            const Type* ty = resolve_type_expr(ta.get(), res);
            if (!ty) return nullptr;
            resolved_targs.push_back(ty);
        }
    }

    if (lit.type_name.empty()) {
        // `{...}` takes its type from the position it is written in. One that is
        // expected to be a slice only gets here if it names fields.
        if (hint == nullptr || !hint->is_user_struct()) {
            const bool positional = !lit.fields.empty() && !lit.fields[0].name.has_value();
            if (hint == nullptr) {
                diag_.report_error(span, positional
                                             ? "cannot infer type of slice literal; write `[]T{...}`"
                                         : lit.fields.empty()
                                             ? "cannot infer type of literal; write `Name{}` or `[]T{}`"
                                             : "cannot infer type of struct literal; write `Name{...}`");
            } else if (hint->is_slice()) {
                diag_.report_error(span, std::format("literal of slice type '{}' cannot name fields", hint->name));
            } else if (hint->is_array() || hint->is_map()) {
                diag_.report_error(span, std::format("cannot infer type of {} literal; write `{}{{...}}`",
                                                     hint->is_array() ? "array" : "map", hint->name));
            } else if (hint->is_pointer() && hint->elem->is_user_struct()) {
                diag_.report_error(span, std::format("cannot infer type of struct literal: expected type '{}' "
                                                     "is a pointer; write `&{}{{...}}`",
                                                     hint->name, hint->elem->name));
            } else if (positional) {
                diag_.report_error(span, std::format("cannot infer type of literal: expected type '{}' "
                                                     "is not a struct or slice", hint->name));
            } else {
                diag_.report_error(span, std::format("cannot infer type of struct literal: expected type '{}' "
                                                     "is not a struct; write `Name{{...}}`", hint->name));
            }
            return nullptr;
        }
        st_ty = hint;
        written_name = hint->name;
        if (st_ty->struct_info->owner_pkg_id != current_pkg_id_ && !st_ty->struct_info->is_public) {
            diag_.report_error(span, std::format("cannot access private struct '{}'", hint->name));
            return nullptr;
        }
    } else if (!lit.pkg_alias.empty()) {
        auto dep_id = lookup_import(lit.pkg_alias);
        if (!dep_id) {
            diag_.report_error(span, std::format("undefined package '{}'", lit.pkg_alias));
            return nullptr;
        }
        const PackageSema& dep = res.packages[*dep_id];
        if (auto git = dep.generic_structs.find(lit.type_name); git != dep.generic_structs.end()) {
            if (!git->second->is_public) {
                diag_.report_error(span, std::format("cannot access private struct '{}.{}'",
                                                     lit.pkg_alias, lit.type_name));
                return nullptr;
            }
            if (lit.type_args.empty()) {
                diag_.report_error(span, std::format("generic struct '{}.{}' requires type arguments",
                                                     lit.pkg_alias, lit.type_name));
                return nullptr;
            }
            st_ty = instantiate_generic_struct(*dep_id, lit.type_name, resolved_targs, span, res);
            if (!st_ty) return nullptr;
        } else if (auto ait = dep.generic_type_aliases.find(lit.type_name); ait != dep.generic_type_aliases.end()) {
            if (!ait->second->is_public) {
                diag_.report_error(span, std::format("cannot access private type '{}.{}'",
                                                     lit.pkg_alias, lit.type_name));
                return nullptr;
            }
            if (lit.type_args.empty()) {
                diag_.report_error(span, std::format("generic type alias '{}.{}' requires type arguments",
                                                     lit.pkg_alias, lit.type_name));
                return nullptr;
            }
            st_ty = instantiate_generic_alias(*dep_id, lit.type_name, resolved_targs, span, res);
            if (!st_ty) return nullptr;
            if (!st_ty->is_user_struct()) {
                diag_.report_error(span, std::format("'{}.{}' is not a struct type", lit.pkg_alias, lit.type_name));
                return nullptr;
            }
        } else if (auto ait = dep.type_aliases.find(lit.type_name); ait != dep.type_aliases.end()) {
            if (!ait->second->is_public) {
                diag_.report_error(span, std::format("cannot access private type '{}.{}'",
                                                     lit.pkg_alias, lit.type_name));
                return nullptr;
            }
            if (!lit.type_args.empty()) {
                diag_.report_error(span, std::format("type '{}.{}' is not generic", lit.pkg_alias, lit.type_name));
                return nullptr;
            }
            st_ty = resolve_type_alias(*dep_id, ait->second, span, res);
            if (!st_ty) return nullptr;
            if (!st_ty->is_user_struct()) {
                diag_.report_error(span, std::format("'{}.{}' is not a struct type", lit.pkg_alias, lit.type_name));
                return nullptr;
            }
        } else {
            auto it = dep.named_structs.find(lit.type_name);
            if (it == dep.named_structs.end()) {
                diag_.report_error(span, std::format("package '{}' has no struct '{}'",
                                                     lit.pkg_alias, lit.type_name));
                return nullptr;
            }
            if (!it->second->struct_info->is_public) {
                diag_.report_error(span, std::format("cannot access private struct '{}.{}'",
                                                     lit.pkg_alias, lit.type_name));
                return nullptr;
            }
            if (!lit.type_args.empty()) {
                diag_.report_error(span, std::format("struct '{}.{}' is not generic",
                                                     lit.pkg_alias, lit.type_name));
                return nullptr;
            }
            st_ty = it->second;
        }
    } else {
        const PackageSema& cur = res.packages[current_pkg_id_];
        if (cur.generic_structs.contains(lit.type_name)) {
            if (lit.type_args.empty()) {
                diag_.report_error(span, std::format("generic struct '{}' requires type arguments", lit.type_name));
                return nullptr;
            }
            st_ty = instantiate_generic_struct(current_pkg_id_, lit.type_name, resolved_targs, span, res);
            if (!st_ty) return nullptr;
        } else if (cur.generic_type_aliases.contains(lit.type_name)) {
            if (lit.type_args.empty()) {
                diag_.report_error(span, std::format("generic type alias '{}' requires type arguments", lit.type_name));
                return nullptr;
            }
            st_ty = instantiate_generic_alias(current_pkg_id_, lit.type_name, resolved_targs, span, res);
            if (!st_ty) return nullptr;
            if (!st_ty->is_user_struct()) {
                diag_.report_error(span, std::format("'{}' is not a struct type", lit.type_name));
                return nullptr;
            }
        } else if (auto ait = cur.type_aliases.find(lit.type_name); ait != cur.type_aliases.end()) {
            if (!lit.type_args.empty()) {
                diag_.report_error(span, std::format("type '{}' is not generic", lit.type_name));
                return nullptr;
            }
            st_ty = resolve_type_alias(current_pkg_id_, ait->second, span, res);
            if (!st_ty) return nullptr;
            if (!st_ty->is_user_struct()) {
                diag_.report_error(span, std::format("'{}' is not a struct type", lit.type_name));
                return nullptr;
            }
        } else {
            auto it = cur.named_structs.find(lit.type_name);
            if (it == cur.named_structs.end()) {
                diag_.report_error(span, std::format("unknown struct type '{}' in struct literal", lit.type_name));
                return nullptr;
            }
            if (!lit.type_args.empty()) {
                diag_.report_error(span, std::format("struct '{}' is not generic", lit.type_name));
                return nullptr;
            }
            st_ty = it->second;
        }
    }

    const StructInfo* sinfo = st_ty->struct_info;
    const bool is_foreign = (sinfo->owner_pkg_id != current_pkg_id_);

    if (lit.fields.empty()) {
        return st_ty;
    }

    bool is_named = lit.fields[0].name.has_value();
    if (!is_named) {
        // Struct literals name their fields, so reordering or inserting a field
        // cannot silently change what a literal means.
        std::string suggestion;
        for (size_t i = 0; i < sinfo->fields.size() && i < lit.fields.size(); ++i) {
            suggestion += std::format("{}{}: ...", i == 0 ? "" : ", ", sinfo->fields[i].name);
        }
        diag_.report_error(span, std::format("struct literal of '{}' must name its fields: write `{}{{{}}}`",
                                             written_name, lit.type_name.empty() ? "" : written_name,
                                             suggestion));
        return st_ty;
    } else {
        std::unordered_set<std::string> seen;
        for (const auto& f : lit.fields) {
            const std::string& fname = *f.name;
            if (!seen.insert(fname).second) {
                diag_.report_error(f.span, std::format("duplicate field '{}' in struct literal", fname));
                continue;
            }
            auto fit = sinfo->field_map.find(fname);
            if (fit == sinfo->field_map.end()) {
                diag_.report_error(f.span, std::format("unknown field '{}' in struct '{}'", fname, sinfo->name));
                continue;
            }
            const auto& sf = sinfo->fields[fit->second];
            if (is_foreign && !sf.is_public) {
                diag_.report_error(f.span,
                                   std::format("cannot initialize private field '{}' of struct '{}'",
                                               fname, sinfo->name));
            }
            const Type* expected = sf.type;
            const Type* actual = check_expr(f.value.get(), res, expected);
            if (actual && expected && !is_assignable(expected, f.value.get(), res)) {
                diag_.report_error(f.span,
                                   std::format("cannot use '{}' as field '{}' of type '{}'",
                                               actual->name, fname, expected->name));
            }
        }
    }

    return st_ty;
}

const Type* TypeChecker::check_slice_lit(const SliceLitExpr& lit, SourceSpan span, SemaResult& res,
                                         const Type* hint) {
    // Without an element type, shape_untyped_lit has seen that the expected type is a slice.
    const Type* elem_ty = lit.elem_type ? resolve_type_expr(lit.elem_type.get(), res)
                          : hint != nullptr ? hint->elem
                                            : nullptr;
    if (!elem_ty) return nullptr;
    if (elem_ty->is_void()) {
        diag_.report_error(span, "slice element type cannot be 'void'");
        return nullptr;
    }
    for (const auto& el : lit.elems) {
        const Type* ety = check_expr(el.get(), res, elem_ty);
        if (ety && !is_assignable(elem_ty, el.get(), res)) {
            diag_.report_error(el->span,
                               std::format("cannot use '{}' as element of type '{}'", ety->name, elem_ty->name));
        }
    }
    return res.types.slice_of(elem_ty);
}

const Type* TypeChecker::check_array_lit(const ArrayLitExpr& lit, SourceSpan span, SemaResult& res) {
    const Type* array_ty = resolve_type_expr(lit.type.get(), res);
    if (!array_ty) return nullptr;
    const Type* elem_ty = array_ty->elem;
    for (const auto& el : lit.elems) {
        const Type* ety = check_expr(el.get(), res, elem_ty);
        if (ety && !is_assignable(elem_ty, el.get(), res)) {
            diag_.report_error(el->span,
                               std::format("cannot use '{}' as element of type '{}'", ety->name, elem_ty->name));
        }
    }
    if (lit.elems.size() > array_ty->array_len) {
        diag_.report_error(span, std::format("array literal has {} elements, but '{}' holds {}",
                                             lit.elems.size(), array_ty->name, array_ty->array_len));
    }
    return array_ty;
}

const Type* TypeChecker::check_slice_conv(const SliceConvExpr& conv, SourceSpan span, SemaResult& res) {
    const Type* elem_ty = resolve_type_expr(conv.elem_type.get(), res);
    if (!elem_ty) return nullptr;
    if (elem_ty->is_void()) {
        diag_.report_error(span, "slice element type cannot be 'void'");
        return nullptr;
    }
    const Type* target_ty = res.types.slice_of(elem_ty);
    const Type* arg_ty = check_expr(conv.arg.get(), res, target_ty);
    if (!arg_ty) return nullptr;
    bool ok = (arg_ty == target_ty) ||
              (elem_ty == res.types.u8_t() && arg_ty->is_string());
    if (!ok) {
        diag_.report_error(span, std::format("cannot convert '{}' to '{}'", arg_ty->name, target_ty->name));
        return nullptr;
    }
    return target_ty;
}

const Type* TypeChecker::check_map_lit(const MapLitExpr& lit, SourceSpan span, SemaResult& res) {
    const Type* key_ty = resolve_type_expr(lit.key_type.get(), res);
    const Type* val_ty = resolve_type_expr(lit.val_type.get(), res);
    if (!key_ty || !val_ty) return nullptr;
    if (!key_ty->is_comparable()) {
        diag_.report_error(span, std::format("invalid map key type '{}'", key_ty->name));
        return nullptr;
    }
    if (val_ty->is_void()) {
        diag_.report_error(span, "map value type cannot be 'void'");
        return nullptr;
    }
    for (const auto& e : lit.entries) {
        const Type* kty = check_expr(e.key.get(), res, key_ty);
        const Type* vty = check_expr(e.val.get(), res, val_ty);
        if (kty && !is_assignable(key_ty, e.key.get(), res)) {
            diag_.report_error(e.key->span,
                               std::format("cannot use '{}' as map key of type '{}'", kty->name, key_ty->name));
        }
        if (vty && !is_assignable(val_ty, e.val.get(), res)) {
            diag_.report_error(e.val->span,
                               std::format("cannot use '{}' as map value of type '{}'", vty->name, val_ty->name));
        }
    }
    return res.types.map_of(key_ty, val_ty);
}

const Type* TypeChecker::check_make(const MakeExpr& mk, SourceSpan span, SemaResult& res) {
    const Type* target_ty = resolve_type_expr(mk.type.get(), res);
    if (!target_ty) return nullptr;

    if (target_ty->is_slice()) {
        if (mk.args.empty() || mk.args.size() > 2) {
            diag_.report_error(span, "make([]T, ...) expects 1 or 2 length/capacity arguments");
            return target_ty;
        }
        for (const auto& a : mk.args) {
            const Type* aty = check_expr(a.get(), res, res.types.i64_t());
            if (aty && !aty->is_plain_integer()) {
                diag_.report_error(a->span,
                                   std::format("slice length/capacity must be integer, got '{}'", aty->name));
            }
        }
        return target_ty;
    }

    if (target_ty->is_map()) {
        if (mk.args.size() > 1) {
            diag_.report_error(span, "make(map[K]V, ...) expects at most 1 capacity hint");
            return target_ty;
        }
        if (!mk.args.empty()) {
            const Type* aty = check_expr(mk.args[0].get(), res, res.types.i64_t());
            if (aty && !aty->is_plain_integer()) {
                diag_.report_error(mk.args[0]->span,
                                   std::format("map capacity hint must be integer, got '{}'", aty->name));
            }
        }
        return target_ty;
    }

    diag_.report_error(span, std::format("cannot make type '{}' (expected slice or map)", target_ty->name));
    return nullptr;
}

} // namespace baf_lang
