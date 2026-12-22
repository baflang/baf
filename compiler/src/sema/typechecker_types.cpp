#include "sema/typechecker.hpp"

#include <format>
#include <type_traits>
#include <utility>

namespace baf_lang {

std::optional<uint64_t> TypeChecker::eval_array_len(const Expr* len, SemaResult& res) {
    // An array of any type this large could not be allocated anyway.
    constexpr uint64_t max_len = uint64_t{1} << 32;
    const auto value = eval_const_expr(len, nullptr, res, true);
    if (!value) return std::nullopt;
    if (value->type == nullptr || !value->type->is_plain_integer()) {
        diag_.report_error(len->span, std::format("array length must be an integer constant, got '{}'",
                                                  value->type ? value->type->name : "<err>"));
        return std::nullopt;
    }
    if (value->type->is_signed() && value->i64_val < 0) {
        diag_.report_error(len->span, std::format("array length {} is negative", value->i64_val));
        return std::nullopt;
    }
    const uint64_t n = value->type->is_signed() ? static_cast<uint64_t>(value->i64_val) : value->u64_val;
    if (n > max_len) {
        diag_.report_error(len->span, std::format("array length {} is too large", n));
        return std::nullopt;
    }
    return n;
}

const Type* TypeChecker::resolve_type_expr(const TypeExpr* te, SemaResult& res) {
    if (te == nullptr) {
        return nullptr;
    }
    return std::visit([&](const auto& node) -> const Type* {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, NamedTypeExpr>) {
            if (node.pkg_alias.empty() && node.type_args.empty()) {
                for (auto it = type_param_scopes_.rbegin(); it != type_param_scopes_.rend(); ++it) {
                    if (auto found = it->find(node.name); found != it->end()) {
                        return found->second;
                    }
                }
            }
            if (node.pkg_alias.empty() &&
                (node.name == "elem_of" || node.name == "key_of" || node.name == "val_of")) {
                if (node.type_args.size() != 1) {
                    diag_.report_error(te->span, std::format("'{}' expects 1 type argument", node.name));
                    return nullptr;
                }
                const Type* inner = resolve_type_expr(node.type_args[0].get(), res);
                if (!inner) return nullptr;
                if (node.name == "elem_of") {
                    if (!inner->is_pointer() && !inner->is_slice()) {
                        diag_.report_error(te->span,
                                           std::format("elem_of<T> requires pointer or slice, got '{}'", inner->name));
                        return nullptr;
                    }
                    return inner->elem;
                }
                if (!inner->is_map()) {
                    diag_.report_error(te->span,
                                       std::format("'{}<T>' requires map type, got '{}'", node.name, inner->name));
                    return nullptr;
                }
                return (node.name == "key_of") ? inner->key : inner->val;
            }
            auto resolve_targs = [&](std::vector<const Type*>& out) -> bool {
                out.reserve(node.type_args.size());
                for (const auto& ta : node.type_args) {
                    const Type* ty = resolve_type_expr(ta.get(), res);
                    if (!ty) return false;
                    out.push_back(ty);
                }
                return true;
            };
            if (!node.pkg_alias.empty()) {
                auto dep_id = lookup_import(node.pkg_alias);
                if (!dep_id) {
                    diag_.report_error(te->span, std::format("undefined package '{}'", node.pkg_alias));
                    return nullptr;
                }
                const PackageSema& dep = res.packages[*dep_id];
                if (auto it = dep.named_structs.find(node.name); it != dep.named_structs.end()) {
                    if (!it->second->struct_info->is_public) {
                        diag_.report_error(te->span,
                                           std::format("cannot access private type '{}.{}'", node.pkg_alias, node.name));
                        return nullptr;
                    }
                    if (!node.type_args.empty()) {
                        diag_.report_error(te->span, std::format("type '{}.{}' is not generic", node.pkg_alias, node.name));
                        return nullptr;
                    }
                    return it->second;
                }
                if (auto it = dep.named_interfaces.find(node.name); it != dep.named_interfaces.end()) {
                    if (!it->second->interface_info->is_public) {
                        diag_.report_error(te->span,
                                           std::format("cannot access private type '{}.{}'", node.pkg_alias, node.name));
                        return nullptr;
                    }
                    if (!node.type_args.empty()) {
                        diag_.report_error(te->span, std::format("type '{}.{}' is not generic", node.pkg_alias, node.name));
                        return nullptr;
                    }
                    return it->second;
                }
                if (auto it = dep.named_enums.find(node.name); it != dep.named_enums.end()) {
                    if (!it->second->enum_info->is_public) {
                        diag_.report_error(te->span,
                                           std::format("cannot access private type '{}.{}'", node.pkg_alias, node.name));
                        return nullptr;
                    }
                    if (!node.type_args.empty()) {
                        diag_.report_error(te->span, std::format("type '{}.{}' is not generic", node.pkg_alias, node.name));
                        return nullptr;
                    }
                    return it->second;
                }
                if (auto it = dep.generic_structs.find(node.name); it != dep.generic_structs.end()) {
                    if (!it->second->is_public) {
                        diag_.report_error(te->span,
                                           std::format("cannot access private type '{}.{}'", node.pkg_alias, node.name));
                        return nullptr;
                    }
                    if (node.type_args.empty()) {
                        diag_.report_error(te->span,
                                           std::format("generic struct '{}.{}' requires type arguments", node.pkg_alias, node.name));
                        return nullptr;
                    }
                    std::vector<const Type*> targs;
                    if (!resolve_targs(targs)) return nullptr;
                    return instantiate_generic_struct(*dep_id, node.name, targs, te->span, res);
                }
                if (auto it = dep.generic_interfaces.find(node.name); it != dep.generic_interfaces.end()) {
                    if (!it->second->is_public) {
                        diag_.report_error(te->span,
                                           std::format("cannot access private type '{}.{}'", node.pkg_alias, node.name));
                        return nullptr;
                    }
                    if (node.type_args.empty()) {
                        diag_.report_error(te->span,
                                           std::format("generic interface '{}.{}' requires type arguments", node.pkg_alias, node.name));
                        return nullptr;
                    }
                    std::vector<const Type*> targs;
                    if (!resolve_targs(targs)) return nullptr;
                    return instantiate_generic_interface(*dep_id, node.name, targs, te->span, res);
                }
                if (auto it = dep.generic_enums.find(node.name); it != dep.generic_enums.end()) {
                    if (!it->second->is_public) {
                        diag_.report_error(te->span,
                                           std::format("cannot access private type '{}.{}'", node.pkg_alias, node.name));
                        return nullptr;
                    }
                    if (node.type_args.empty()) {
                        diag_.report_error(te->span,
                                           std::format("generic enum '{}.{}' requires type arguments", node.pkg_alias, node.name));
                        return nullptr;
                    }
                    std::vector<const Type*> targs;
                    if (!resolve_targs(targs)) return nullptr;
                    return instantiate_generic_enum(*dep_id, node.name, targs, te->span, res);
                }
                if (auto it = dep.type_aliases.find(node.name); it != dep.type_aliases.end()) {
                    if (!it->second->is_public) {
                        diag_.report_error(te->span,
                                           std::format("cannot access private type '{}.{}'", node.pkg_alias, node.name));
                        return nullptr;
                    }
                    if (!node.type_args.empty()) {
                        diag_.report_error(te->span, std::format("type '{}.{}' is not generic", node.pkg_alias, node.name));
                        return nullptr;
                    }
                    return resolve_type_alias(*dep_id, it->second, te->span, res);
                }
                if (auto it = dep.generic_type_aliases.find(node.name); it != dep.generic_type_aliases.end()) {
                    if (!it->second->is_public) {
                        diag_.report_error(te->span,
                                           std::format("cannot access private type '{}.{}'", node.pkg_alias, node.name));
                        return nullptr;
                    }
                    if (node.type_args.empty()) {
                        diag_.report_error(te->span,
                                           std::format("generic type alias '{}.{}' requires type arguments", node.pkg_alias, node.name));
                        return nullptr;
                    }
                    std::vector<const Type*> targs;
                    if (!resolve_targs(targs)) return nullptr;
                    return instantiate_generic_alias(*dep_id, node.name, targs, te->span, res);
                }
                diag_.report_error(te->span,
                                   std::format("package '{}' has no type '{}'", node.pkg_alias, node.name));
                return nullptr;
            }
            if (const Type* prim = res.types.lookup_builtin(node.name)) {
                if (!node.type_args.empty()) {
                    diag_.report_error(te->span, std::format("builtin type '{}' is not generic", node.name));
                    return nullptr;
                }
                return prim;
            }
            const PackageSema& cur = res.packages[current_pkg_id_];
            if (auto it = cur.named_structs.find(node.name); it != cur.named_structs.end()) {
                if (!node.type_args.empty()) {
                    diag_.report_error(te->span, std::format("type '{}' is not generic", node.name));
                    return nullptr;
                }
                return it->second;
            }
            if (auto it = cur.named_interfaces.find(node.name); it != cur.named_interfaces.end()) {
                if (!node.type_args.empty()) {
                    diag_.report_error(te->span, std::format("type '{}' is not generic", node.name));
                    return nullptr;
                }
                return it->second;
            }
            if (auto it = cur.named_enums.find(node.name); it != cur.named_enums.end()) {
                if (!node.type_args.empty()) {
                    diag_.report_error(te->span, std::format("type '{}' is not generic", node.name));
                    return nullptr;
                }
                return it->second;
            }
            if (cur.generic_structs.contains(node.name)) {
                if (node.type_args.empty()) {
                    diag_.report_error(te->span, std::format("generic struct '{}' requires type arguments", node.name));
                    return nullptr;
                }
                std::vector<const Type*> targs;
                if (!resolve_targs(targs)) return nullptr;
                return instantiate_generic_struct(current_pkg_id_, node.name, targs, te->span, res);
            }
            if (cur.generic_interfaces.contains(node.name)) {
                if (node.type_args.empty()) {
                    diag_.report_error(te->span, std::format("generic interface '{}' requires type arguments", node.name));
                    return nullptr;
                }
                std::vector<const Type*> targs;
                if (!resolve_targs(targs)) return nullptr;
                return instantiate_generic_interface(current_pkg_id_, node.name, targs, te->span, res);
            }
            if (cur.generic_enums.contains(node.name)) {
                if (node.type_args.empty()) {
                    diag_.report_error(te->span, std::format("generic enum '{}' requires type arguments", node.name));
                    return nullptr;
                }
                std::vector<const Type*> targs;
                if (!resolve_targs(targs)) return nullptr;
                return instantiate_generic_enum(current_pkg_id_, node.name, targs, te->span, res);
            }
            if (auto it = cur.type_aliases.find(node.name); it != cur.type_aliases.end()) {
                if (!node.type_args.empty()) {
                    diag_.report_error(te->span, std::format("type '{}' is not generic", node.name));
                    return nullptr;
                }
                return resolve_type_alias(current_pkg_id_, it->second, te->span, res);
            }
            if (cur.generic_type_aliases.contains(node.name)) {
                if (node.type_args.empty()) {
                    diag_.report_error(te->span, std::format("generic type alias '{}' requires type arguments", node.name));
                    return nullptr;
                }
                std::vector<const Type*> targs;
                if (!resolve_targs(targs)) return nullptr;
                return instantiate_generic_alias(current_pkg_id_, node.name, targs, te->span, res);
            }
            diag_.report_error(te->span, std::format("unknown type '{}'", node.name));
            return nullptr;
        } else if constexpr (std::is_same_v<T, PointerTypeExpr>) {
            const Type* elem = resolve_type_expr(node.elem.get(), res);
            if (!elem) return nullptr;
            if (elem->is_void()) {
                diag_.report_error(te->span, "pointer to 'void' is not allowed");
                return nullptr;
            }
            if (elem->is_tuple()) {
                diag_.report_error(te->span, "pointer to tuple type is not allowed");
                return nullptr;
            }
            return res.types.ptr_to(elem);
        } else if constexpr (std::is_same_v<T, SliceTypeExpr>) {
            const Type* elem = resolve_type_expr(node.elem.get(), res);
            if (!elem) return nullptr;
            if (elem->is_void()) {
                diag_.report_error(te->span, "slice of 'void' is not allowed");
                return nullptr;
            }
            if (elem->is_tuple()) {
                diag_.report_error(te->span, "slice of tuple type is not allowed");
                return nullptr;
            }
            return res.types.slice_of(elem);
        } else if constexpr (std::is_same_v<T, ArrayTypeExpr>) {
            const Type* elem = resolve_type_expr(node.elem.get(), res);
            const auto len = eval_array_len(node.len.get(), res);
            if (!elem || !len) return nullptr;
            if (elem->is_void()) {
                diag_.report_error(te->span, "array of 'void' is not allowed");
                return nullptr;
            }
            if (elem->is_tuple()) {
                diag_.report_error(te->span, "array of tuple type is not allowed");
                return nullptr;
            }
            const Type* array = res.types.array_of(elem, *len);
            // Field types may be incomplete here, so this is checked once the program is declared.
            untraced_checks_.push_back(UntracedCheck{
                array,
                std::format("'{}' holds more than {} garbage-collected references; use a slice", array->name,
                            kMaxArrayRefs),
                SourceSite{te->span, diag_.file()}, kMaxArrayRefs});
            return array;
        } else if constexpr (std::is_same_v<T, MapTypeExpr>) {
            const Type* key = resolve_type_expr(node.key.get(), res);
            const Type* val = resolve_type_expr(node.val.get(), res);
            if (!key || !val) return nullptr;
            if (!key->is_comparable()) {
                diag_.report_error(te->span,
                                   std::format("invalid map key type '{}' (must be comparable)", key->name));
                return nullptr;
            }
            if (val->is_void()) {
                diag_.report_error(te->span, "map value type cannot be 'void'");
                return nullptr;
            }
            if (val->is_tuple()) {
                diag_.report_error(te->span, "map value type cannot be tuple type");
                return nullptr;
            }
            return res.types.map_of(key, val);
        } else if constexpr (std::is_same_v<T, FuncTypeExpr>) {
            std::vector<const Type*> params;
            params.reserve(node.params.size());
            for (const auto& p : node.params) {
                const Type* pty = resolve_type_expr(p.get(), res);
                if (!pty) return nullptr;
                if (pty->is_void()) {
                    diag_.report_error(p->span, "function parameter type cannot be 'void'");
                    return nullptr;
                }
                if (pty->is_tuple()) {
                    diag_.report_error(p->span, "function parameter type cannot be tuple type");
                    return nullptr;
                }
                params.push_back(pty);
            }
            if (node.is_variadic && !params.empty()) {
                params.back() = res.types.slice_of(params.back());
            }
            const Type* ret = node.return_type ? resolve_type_expr(node.return_type.get(), res) : res.types.void_t();
            if (!ret) return nullptr;
            return res.types.func_of(std::move(params), ret, node.is_variadic);
        } else {
            std::vector<const Type*> elems;
            elems.reserve(node.elems.size());
            for (const auto& el : node.elems) {
                const Type* ety = resolve_type_expr(el.get(), res);
                if (!ety) return nullptr;
                if (ety->is_void()) {
                    diag_.report_error(el->span, "return tuple element cannot be 'void'");
                    return nullptr;
                }
                if (ety->is_tuple()) {
                    diag_.report_error(el->span, "nested tuple return types are not allowed");
                    return nullptr;
                }
                elems.push_back(ety);
            }
            return res.types.tuple_of(std::move(elems));
        }
    }, te->node);
}

const Type* TypeChecker::resolve_param_type(const Param& param, SemaResult& res) {
    const Type* type = resolve_type_expr(param.type.get(), res);
    return type != nullptr && param.is_variadic ? res.types.slice_of(type) : type;
}

} // namespace baf_lang
