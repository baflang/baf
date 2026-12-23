#include "sema/typechecker_internal.hpp"
#include "ast/ast_clone.hpp"

#include <algorithm>
#include <format>
#include <type_traits>
#include <unordered_set>
#include <utility>

namespace baf_lang {

using sema_detail::convert_const_numeric;
using sema_detail::fold_int_binary;
using sema_detail::is_untyped_float_lit;
using sema_detail::is_untyped_int_lit;
using sema_detail::make_int_const;

bool TypeChecker::is_valid_attr_field_type(const Type* ty) const noexcept {
    if (ty == nullptr) return false;
    if (ty->is_bool() || ty->is_numeric() || ty->is_string() || ty->is_func()) {
        return true;
    }
    // The elements of slices and maps and the value of an interface are checked once they are known.
    if (ty->is_slice() || ty->is_map() || ty->is_interface() || ty->is_any()) return true;
    if (ty->is_pointer()) return ty->elem->is_user_struct();
    if (ty->is_array()) return is_valid_attr_field_type(ty->elem);
    if (ty->is_payload_enum()) {
        return std::ranges::all_of(ty->enum_info->variants, [&](const EnumVariantInfo& variant) {
            return variant.payload == nullptr || is_valid_attr_field_type(variant.payload);
        });
    }
    if (ty->is_struct()) {
        for (const auto& f : ty->struct_info->fields) {
            if (!is_valid_attr_field_type(f.type)) {
                return false;
            }
        }
        return true;
    }
    return false;
}

ConstVal TypeChecker::make_zero_const_val(const Type* ty) const {
    ConstVal cv;
    cv.type = ty;
    if (ty != nullptr && ty->is_struct()) {
        cv.struct_fields.reserve(ty->struct_info->fields.size());
        for (const auto& f : ty->struct_info->fields) {
            cv.struct_fields.push_back(make_zero_const_val(f.type));
        }
    } else if (ty != nullptr && ty->is_array()) {
        cv.struct_fields.reserve(ty->array_len);
        for (uint64_t i = 0; i < ty->array_len; ++i) {
            cv.struct_fields.push_back(make_zero_const_val(ty->elem));
        }
    }
    return cv;
}

std::optional<TypeChecker::ComptimeFieldBinding>
TypeChecker::lookup_comptime_field(std::string_view name) const {
    for (auto it = comptime_field_scopes_.rbegin(); it != comptime_field_scopes_.rend(); ++it) {
        if (auto found = it->find(std::string(name)); found != it->end()) {
            if (found->second.struct_type == nullptr) return std::nullopt;
            return found->second;
        }
    }
    return std::nullopt;
}

namespace {

bool is_comptime_predicate_name(std::string_view name) noexcept {
    return name == "is_bool" || name == "is_signed" || name == "is_unsigned" ||
           name == "is_int" || name == "is_float" || name == "is_string" ||
           name == "is_struct" || name == "is_enum" || name == "is_array" ||
           name == "is_slice" || name == "is_map" ||
           name == "is_ptr" || name == "is_interface" ||
           name == "is_same" || name == "implements" ||
           name == "has_attr" || name == "type_attr";
}

bool eval_type_predicate(std::string_view name, const Type* t) noexcept {
    if (name == "is_bool") return t->is_bool();
    if (name == "is_signed") return t->is_signed();
    if (name == "is_unsigned") return t->is_unsigned();
    if (name == "is_int") return t->is_plain_integer();
    if (name == "is_float") return t->is_float();
    if (name == "is_string") return t->is_string();
    if (name == "is_struct") return t->is_user_struct();
    if (name == "is_enum") return t->is_enum();
    if (name == "is_array") return t->is_array();
    if (name == "is_slice") return t->is_slice();
    if (name == "is_map") return t->is_map();
    if (name == "is_ptr") return t->is_pointer();
    if (name == "is_interface") return t->is_interface();
    return false;
}

} // namespace

ConstVal sema_detail::make_int_const(const Type* ty, uint64_t raw_val) {
    ConstVal cv;
    cv.type = ty;
    if (ty->is_float()) {
        cv.f64_val = static_cast<double>(raw_val);
    } else if (ty->is_signed()) {
        cv.i64_val = static_cast<int64_t>(raw_val);
    } else {
        cv.u64_val = raw_val;
    }
    return cv;
}

bool sema_detail::convert_const_numeric(const ConstVal& src, const Type* dst_ty, ConstVal& out) {
    if (!src.type || !dst_ty || !src.type->is_numeric() || !dst_ty->is_plain_numeric()) {
        return false;
    }
    out = ConstVal{};
    out.type = dst_ty;
    if (dst_ty->is_float()) {
        if (src.type->is_float()) out.f64_val = src.f64_val;
        else if (src.type->is_signed()) out.f64_val = static_cast<double>(src.i64_val);
        else out.f64_val = static_cast<double>(src.u64_val);
    } else if (dst_ty->is_signed()) {
        int64_t v = 0;
        if (src.type->is_float()) v = static_cast<int64_t>(src.f64_val);
        else if (src.type->is_signed()) v = src.i64_val;
        else v = static_cast<int64_t>(src.u64_val);
        switch (dst_ty->bit_width()) {
        case 8: v = static_cast<int8_t>(v); break;
        case 16: v = static_cast<int16_t>(v); break;
        case 32: v = static_cast<int32_t>(v); break;
        default: break;
        }
        out.i64_val = v;
    } else {
        uint64_t v = 0;
        if (src.type->is_float()) v = static_cast<uint64_t>(src.f64_val);
        else if (src.type->is_signed()) v = static_cast<uint64_t>(src.i64_val);
        else v = src.u64_val;
        switch (dst_ty->bit_width()) {
        case 8: v = static_cast<uint8_t>(v); break;
        case 16: v = static_cast<uint16_t>(v); break;
        case 32: v = static_cast<uint32_t>(v); break;
        default: break;
        }
        out.u64_val = v;
    }
    return true;
}

std::optional<ConstVal> sema_detail::fold_int_binary(TokenKind op, const Type* ty, uint64_t a, uint64_t b,
                                                     std::string_view& error) {
    const bool is_signed = ty->is_signed();
    const auto sa = static_cast<int64_t>(a);
    const auto sb = static_cast<int64_t>(b);
    uint64_t v = 0;
    switch (op) {
    case TokenKind::Plus: v = a + b; break;
    case TokenKind::Minus: v = a - b; break;
    case TokenKind::Star: v = a * b; break;
    case TokenKind::Slash:
        if (b == 0) {
            error = "division by zero in constant expression";
            return std::nullopt;
        }
        if (!is_signed) v = a / b;
        else v = (sb == -1) ? 0 - a : static_cast<uint64_t>(sa / sb);
        break;
    case TokenKind::Percent:
        if (b == 0) {
            error = "modulo by zero in constant expression";
            return std::nullopt;
        }
        if (!is_signed) v = a % b;
        else v = (sb == -1) ? 0 : static_cast<uint64_t>(sa % sb);
        break;
    case TokenKind::Amp: v = a & b; break;
    case TokenKind::Pipe: v = a | b; break;
    case TokenKind::Caret: v = a ^ b; break;
    case TokenKind::Shl:
    case TokenKind::Shr:
        if (is_signed && sb < 0) {
            error = "negative shift amount in constant expression";
            return std::nullopt;
        }
        if (op == TokenKind::Shl) v = (b < 64) ? a << b : 0;
        else if (is_signed) v = static_cast<uint64_t>(sa >> std::min<uint64_t>(b, 63));
        else v = (b < 64) ? a >> b : 0;
        break;
    default:
        error = "unsupported operator in constant expression";
        return std::nullopt;
    }
    ConstVal wrapped;
    convert_const_numeric(make_int_const(ty, v), ty, wrapped);
    return wrapped;
}

std::optional<ConstVal> TypeChecker::eval_const_as(const Expr* e, const Type* to, SemaResult& res,
                                                   bool report_error) {
    if (attr_spec_ == nullptr || to == nullptr) return eval_const_expr(e, to, res, report_error);
    ConstVal out;
    out.type = to;
    if (std::holds_alternative<NilExpr>(e->node)) return out;
    if (!to->is_interface() && !to->is_any()) return eval_const_expr(e, to, res, report_error);
    auto value = eval_const_expr(e, nullptr, res, report_error);
    if (!value || value->type == to) return value;
    if (value->type->is_interface() || value->type->is_any()) return std::nullopt;
    if (value->type->is_pointer()) {
        out.struct_fields.push_back(std::move(*value));
    } else {
        out.object = std::make_shared<StaticObject>(StaticObject{std::move(*value), StaticObject::Kind::Boxed});
    }
    return out;
}

std::optional<ConstVal> TypeChecker::eval_const_expr(
    const Expr* e, const Type* expected_ty, SemaResult& res, bool report_error) {
    if (e == nullptr) return std::nullopt;
    if (expected_ty && expected_ty->is_any()) {
        if (report_error) diag_.report_error(e->span, "'any' values are only available at runtime");
        return std::nullopt;
    }

    if (auto cit = res.comptime_expr_values.find(e); cit != res.comptime_expr_values.end()) {
        return cit->second;
    }
    if (auto ety = try_check_enum_variant(e, expected_ty, res, report_error)) {
        if (*ety == nullptr) return std::nullopt;
        return res.comptime_expr_values.at(e);
    }

    if (sema_detail::is_nil_lit(e) && sema_detail::is_nilable_type(expected_ty)) {
        res.expr_types[e] = expected_ty;
        return make_zero_const_val(expected_ty);
    }
    if (auto fit = res.func_values.find(e); fit != res.func_values.end()) {
        ConstVal cv;
        cv.type = res.expr_types.at(e);
        cv.func = fit->second;
        return cv;
    }
    if (const auto* bl = std::get_if<BoolLitExpr>(&e->node)) {
        ConstVal cv;
        cv.type = res.types.bool_t();
        cv.bool_val = bl->value;
        res.expr_types[e] = res.types.bool_t();
        return cv;
    }
    if (const auto* il = std::get_if<IntLitExpr>(&e->node)) {
        const Type* ty = (expected_ty && expected_ty->is_plain_numeric())
                             ? expected_ty
                             : (il->is_char ? res.types.u8_t() : res.types.i64_t());
        res.expr_types[e] = ty;
        return make_int_const(ty, il->value);
    }
    if (const auto* fl = std::get_if<FloatLitExpr>(&e->node)) {
        const Type* ty = (expected_ty && expected_ty->is_float()) ? expected_ty : res.types.f64_t();
        ConstVal cv;
        cv.type = ty;
        cv.f64_val = fl->value;
        res.expr_types[e] = ty;
        return cv;
    }
    if (const auto* sl = std::get_if<StringLitExpr>(&e->node)) {
        ConstVal cv;
        cv.type = res.types.string_t();
        cv.str_val = sl->value;
        res.expr_types[e] = res.types.string_t();
        return cv;
    }
    if (const auto* id = std::get_if<IdentExpr>(&e->node)) {
        if (const ConstVal* value = lookup_const(id->name)) {
            res.expr_types[e] = value->type;
            return *value;
        }
        if (report_error) {
            diag_.report_error(e->span, std::format("identifier '{}' is not a compile-time constant", id->name));
        }
        return std::nullopt;
    }
    if (const auto* un = std::get_if<UnaryExpr>(&e->node)) {
        if (un->op == TokenKind::Amp && attr_spec_ != nullptr &&
            std::holds_alternative<StructLitExpr>(un->operand->node)) {
            auto init = eval_const_expr(un->operand.get(), nullptr, res, report_error);
            if (!init) return std::nullopt;
            ConstVal cv;
            cv.type = res.types.ptr_to(init->type);
            cv.object = std::make_shared<StaticObject>(StaticObject{std::move(*init)});
            return cv;
        }
        if (un->op == TokenKind::Bang) {
            auto op = eval_const_expr(un->operand.get(), res.types.bool_t(), res, report_error);
            if (!op) return std::nullopt;
            if (!op->type || !op->type->is_bool()) {
                if (report_error) {
                    diag_.report_error(e->span, "operator '!' requires bool operand");
                }
                return std::nullopt;
            }
            ConstVal cv;
            cv.type = res.types.bool_t();
            cv.bool_val = !op->bool_val;
            res.expr_types[e] = res.types.bool_t();
            return cv;
        }
        if (un->op == TokenKind::Plus || un->op == TokenKind::Minus) {
            auto op = eval_const_expr(un->operand.get(), expected_ty, res, report_error);
            if (!op) return std::nullopt;
            if (!op->type || !op->type->is_plain_numeric()) {
                if (report_error) {
                    diag_.report_error(e->span, "unary arithmetic operator requires numeric constant");
                }
                return std::nullopt;
            }
            ConstVal cv = *op;
            if (un->op == TokenKind::Minus) {
                if (cv.type->is_float()) {
                    cv.f64_val = -cv.f64_val;
                } else if (cv.type->is_signed()) {
                    cv.i64_val = static_cast<int64_t>(0 - static_cast<uint64_t>(cv.i64_val));
                } else {
                    cv.u64_val = -cv.u64_val;
                }
                convert_const_numeric(ConstVal(cv), cv.type, cv);
            }
            res.expr_types[e] = cv.type;
            return cv;
        }
        if (report_error) {
            diag_.report_error(e->span, "expression is not a compile-time constant");
        }
        return std::nullopt;
    }
    if (const auto* bin = std::get_if<BinaryExpr>(&e->node)) {
        if (bin->op == TokenKind::AndAnd || bin->op == TokenKind::OrOr) {
            auto lhs = eval_const_expr(bin->lhs.get(), res.types.bool_t(), res, report_error);
            if (!lhs) return std::nullopt;
            if (!lhs->type || !lhs->type->is_bool()) {
                if (report_error) {
                    diag_.report_error(e->span, "logical operator requires 'bool' operands");
                }
                return std::nullopt;
            }
            if (bin->op == TokenKind::AndAnd && !lhs->bool_val) {
                ConstVal cv;
                cv.type = res.types.bool_t();
                cv.bool_val = false;
                res.expr_types[e] = res.types.bool_t();
                return cv;
            }
            if (bin->op == TokenKind::OrOr && lhs->bool_val) {
                ConstVal cv;
                cv.type = res.types.bool_t();
                cv.bool_val = true;
                res.expr_types[e] = res.types.bool_t();
                return cv;
            }
            auto rhs = eval_const_expr(bin->rhs.get(), res.types.bool_t(), res, report_error);
            if (!rhs) return std::nullopt;
            if (!rhs->type || !rhs->type->is_bool()) {
                if (report_error) {
                    diag_.report_error(e->span, "logical operator requires 'bool' operands");
                }
                return std::nullopt;
            }
            ConstVal cv;
            cv.type = res.types.bool_t();
            cv.bool_val = rhs->bool_val;
            res.expr_types[e] = res.types.bool_t();
            return cv;
        }

        const bool lhs_untyped = is_untyped_int_lit(bin->lhs.get()) || is_untyped_float_lit(bin->lhs.get());
        std::optional<ConstVal> lhs;
        std::optional<ConstVal> rhs;
        if (lhs_untyped) {
            rhs = eval_const_expr(bin->rhs.get(), expected_ty, res, report_error);
            if (!rhs) return std::nullopt;
            lhs = eval_const_expr(bin->lhs.get(), rhs->type, res, report_error);
            if (!lhs) return std::nullopt;
        } else {
            const Type* l_hint = (bin->op == TokenKind::Plus || bin->op == TokenKind::Minus ||
                                  bin->op == TokenKind::Star || bin->op == TokenKind::Slash ||
                                  bin->op == TokenKind::Percent || bin->op == TokenKind::Amp ||
                                  bin->op == TokenKind::Pipe || bin->op == TokenKind::Caret ||
                                  bin->op == TokenKind::Shl || bin->op == TokenKind::Shr)
                                     ? expected_ty
                                     : nullptr;
            lhs = eval_const_expr(bin->lhs.get(), l_hint, res, report_error);
            if (!lhs) return std::nullopt;
            rhs = eval_const_expr(bin->rhs.get(), lhs->type, res, report_error);
            if (!rhs) return std::nullopt;
        }
        if (lhs->type != rhs->type) {
            if (report_error) {
                diag_.report_error(e->span, std::format("mismatched constant types '{}' and '{}'",
                                                        lhs->type->name, rhs->type->name));
            }
            return std::nullopt;
        }

        const Type* ty = lhs->type;
        ConstVal out;
        if (bin->op == TokenKind::Eq || bin->op == TokenKind::Neq) {
            auto const_eq = [&](auto& self, const ConstVal& a, const ConstVal& b) -> std::optional<bool> {
                const Type* ct = a.type;
                if (ct == nullptr || ct != b.type) return std::nullopt;
                if (ct->is_bool()) return a.bool_val == b.bool_val;
                if (ct->is_string()) return a.str_val == b.str_val;
                if (ct->is_float()) return a.f64_val == b.f64_val;
                if (ct->is_payload_enum() && ct->is_comparable()) {
                    if (a.struct_fields.empty() || b.struct_fields.empty()) return false;
                    if (a.struct_fields[0].u64_val != b.struct_fields[0].u64_val) return false;
                    if (a.payload == nullptr && b.payload == nullptr) return true;
                    if (a.payload == nullptr || b.payload == nullptr) return std::nullopt;
                    return self(self, *a.payload, *b.payload);
                }
                if (ct->is_array() && ct->is_comparable()) {
                    for (uint64_t i = 0; i < ct->array_len; ++i) {
                        const ConstVal zero = make_zero_const_val(ct->elem);
                        const ConstVal& ae = i < a.struct_fields.size() ? a.struct_fields[i] : zero;
                        const ConstVal& be = i < b.struct_fields.size() ? b.struct_fields[i] : zero;
                        auto elem_eq = self(self, ae, be);
                        if (!elem_eq) return std::nullopt;
                        if (!*elem_eq) return false;
                    }
                    return true;
                }
                if (ct->is_signed()) return a.i64_val == b.i64_val;
                if (ct->is_unsigned()) return a.u64_val == b.u64_val;
                return std::nullopt;
            };
            std::optional<bool> eq = const_eq(const_eq, *lhs, *rhs);
            if (!eq) {
                if (report_error) {
                    diag_.report_error(e->span, std::format("cannot compare constants of type '{}'", ty->name));
                }
                return std::nullopt;
            }
            out.type = res.types.bool_t();
            out.bool_val = (bin->op == TokenKind::Eq) ? *eq : !*eq;
            res.expr_types[e] = res.types.bool_t();
            return out;
        }
        if (bin->op == TokenKind::Lt || bin->op == TokenKind::Le ||
            bin->op == TokenKind::Gt || bin->op == TokenKind::Ge) {
            if (!ty->is_plain_numeric()) {
                if (report_error) {
                    diag_.report_error(e->span, "relational operator requires numeric constants");
                }
                return std::nullopt;
            }
            bool b = false;
            if (ty->is_float()) {
                if (bin->op == TokenKind::Lt) b = lhs->f64_val < rhs->f64_val;
                else if (bin->op == TokenKind::Le) b = lhs->f64_val <= rhs->f64_val;
                else if (bin->op == TokenKind::Gt) b = lhs->f64_val > rhs->f64_val;
                else b = lhs->f64_val >= rhs->f64_val;
            } else if (ty->is_signed()) {
                if (bin->op == TokenKind::Lt) b = lhs->i64_val < rhs->i64_val;
                else if (bin->op == TokenKind::Le) b = lhs->i64_val <= rhs->i64_val;
                else if (bin->op == TokenKind::Gt) b = lhs->i64_val > rhs->i64_val;
                else b = lhs->i64_val >= rhs->i64_val;
            } else {
                if (bin->op == TokenKind::Lt) b = lhs->u64_val < rhs->u64_val;
                else if (bin->op == TokenKind::Le) b = lhs->u64_val <= rhs->u64_val;
                else if (bin->op == TokenKind::Gt) b = lhs->u64_val > rhs->u64_val;
                else b = lhs->u64_val >= rhs->u64_val;
            }
            out.type = res.types.bool_t();
            out.bool_val = b;
            res.expr_types[e] = res.types.bool_t();
            return out;
        }
        if (bin->op == TokenKind::Plus && ty->is_string()) {
            out.type = res.types.string_t();
            out.str_val = lhs->str_val + rhs->str_val;
            res.expr_types[e] = res.types.string_t();
            return out;
        }
        if (ty->is_float() && (bin->op == TokenKind::Plus || bin->op == TokenKind::Minus ||
                               bin->op == TokenKind::Star || bin->op == TokenKind::Slash)) {
            out.type = ty;
            if (bin->op == TokenKind::Plus) out.f64_val = lhs->f64_val + rhs->f64_val;
            else if (bin->op == TokenKind::Minus) out.f64_val = lhs->f64_val - rhs->f64_val;
            else if (bin->op == TokenKind::Star) out.f64_val = lhs->f64_val * rhs->f64_val;
            else out.f64_val = lhs->f64_val / rhs->f64_val;
            if (ty->bit_width() == 32) out.f64_val = static_cast<float>(out.f64_val);
            res.expr_types[e] = ty;
            return out;
        }
        if (ty->is_plain_integer()) {
            const auto bits = [&](const ConstVal& v) {
                return ty->is_signed() ? static_cast<uint64_t>(v.i64_val) : v.u64_val;
            };
            std::string_view error;
            auto folded = fold_int_binary(bin->op, ty, bits(*lhs), bits(*rhs), error);
            if (folded) {
                res.expr_types[e] = ty;
            } else if (report_error) {
                diag_.report_error(e->span, std::string(error));
            }
            return folded;
        }
        if (report_error) {
            diag_.report_error(e->span, "expression is not a compile-time constant");
        }
        return std::nullopt;
    }
    if (const auto* fe = std::get_if<FieldExpr>(&e->node)) {
        if (auto cty = try_check_comptime_field(*fe, e, res)) {
            if (auto cit = res.comptime_expr_values.find(e); cit != res.comptime_expr_values.end()) {
                res.expr_types[e] = *cty;
                return cit->second;
            }
        }
        if (const auto* pkg_id = std::get_if<IdentExpr>(&fe->base->node)) {
            if (!lookup_var(pkg_id->name).has_value() && !lookup_comptime_field(pkg_id->name).has_value()) {
                if (auto dep_id = lookup_import(pkg_id->name)) {
                    const PackageSema& dep = res.packages[*dep_id];
                    auto git = dep.globals.find(fe->field);
                    auto cvit = dep.const_values.find(fe->field);
                    if (git != dep.globals.end() && cvit != dep.const_values.end()) {
                        if (!git->second.is_public) {
                            if (report_error) {
                                diag_.report_error(e->span, std::format("cannot access private symbol '{}.{}'",
                                                                        pkg_id->name, fe->field));
                            }
                            return std::nullopt;
                        }
                        res.qualified_globals[fe] = git->second;
                        res.expr_types[e] = cvit->second.type;
                        return cvit->second;
                    }
                }
            }
        }
        auto base_cv = eval_const_expr(fe->base.get(), nullptr, res, report_error);
        if (!base_cv) return std::nullopt;
        if (base_cv->type && base_cv->type->is_user_struct()) {
            const StructInfo* sinfo = base_cv->type->struct_info;
            auto fit = sinfo->field_map.find(fe->field);
            if (fit == sinfo->field_map.end()) {
                if (report_error) {
                    diag_.report_error(e->span, std::format("struct '{}' has no field '{}'", sinfo->name, fe->field));
                }
                return std::nullopt;
            }
            size_t idx = fit->second;
            if (sinfo->owner_pkg_id != current_pkg_id_ && !sinfo->fields[idx].is_public) {
                if (report_error) {
                    diag_.report_error(e->span, std::format("cannot access private field '{}' of struct '{}'",
                                                            fe->field, sinfo->name));
                }
                return std::nullopt;
            }
            res.fields[fe] = ResolvedField{base_cv->type, idx, false};
            res.expr_types[e] = sinfo->fields[idx].type;
            return base_cv->struct_fields[idx];
        }
        if (report_error) {
            diag_.report_error(e->span, "field access is not a compile-time constant");
        }
        return std::nullopt;
    }
    if (const auto* alit = std::get_if<ArrayLitExpr>(&e->node)) {
        const Type* array_ty = check_array_lit(*alit, e->span, res);
        if (!array_ty || alit->elems.size() > array_ty->array_len) return std::nullopt;
        res.expr_types[e] = array_ty;
        ConstVal cv = make_zero_const_val(array_ty);
        for (size_t i = 0; i < alit->elems.size(); ++i) {
            auto ecv = eval_const_as(alit->elems[i].get(), array_ty->elem, res, report_error);
            if (!ecv || ecv->type != array_ty->elem) return std::nullopt;
            cv.struct_fields[i] = std::move(*ecv);
        }
        return cv;
    }
    // A slice is never a constant, but its literal must not be checked as a struct's.
    // Other expected types leave a literal that was already checked as it is.
    if (expected_ty != nullptr && expected_ty->is_slice()) shape_untyped_lit(e, expected_ty);
    if (const auto* lit = std::get_if<SliceLitExpr>(&e->node); lit != nullptr && attr_spec_ != nullptr) {
        const Type* type = check_expr(e, res, expected_ty);
        if (type == nullptr) return std::nullopt;
        ConstVal cv;
        cv.type = type;
        cv.i64_val = static_cast<int64_t>(lit->elems.size());
        cv.u64_val = lit->elems.size();
        cv.bool_val = lit->elems.empty();
        if (cv.bool_val) return cv;
        ConstVal elems;
        elems.type = res.types.array_of(type->elem, lit->elems.size());
        for (const auto& elem : lit->elems) {
            auto value = eval_const_as(elem.get(), type->elem, res, report_error);
            if (!value || value->type != type->elem) return std::nullopt;
            elems.struct_fields.push_back(std::move(*value));
        }
        cv.object = std::make_shared<StaticObject>(StaticObject{std::move(elems)});
        cv.path = {0};
        return cv;
    }
    if (const auto* slit = std::get_if<StructLitExpr>(&e->node)) {
        const Type* st_ty = check_struct_lit(*slit, e->span, res, expected_ty);
        if (!st_ty || !st_ty->is_struct()) return std::nullopt;
        res.expr_types[e] = st_ty;
        const StructInfo* sinfo = st_ty->struct_info;
        ConstVal cv = make_zero_const_val(st_ty);
        if (!slit->fields.empty()) {
            bool is_named = slit->fields[0].name.has_value();
            if (!is_named) {
                for (size_t i = 0; i < slit->fields.size() && i < sinfo->fields.size(); ++i) {
                    auto fcv = eval_const_as(slit->fields[i].value.get(), sinfo->fields[i].type, res, report_error);
                    if (!fcv || fcv->type != sinfo->fields[i].type) return std::nullopt;
                    cv.struct_fields[i] = std::move(*fcv);
                }
            } else {
                for (const auto& f : slit->fields) {
                    auto fit = sinfo->field_map.find(*f.name);
                    if (fit == sinfo->field_map.end()) continue;
                    size_t idx = fit->second;
                    auto fcv = eval_const_as(f.value.get(), sinfo->fields[idx].type, res, report_error);
                    if (!fcv || fcv->type != sinfo->fields[idx].type) return std::nullopt;
                    cv.struct_fields[idx] = std::move(*fcv);
                }
            }
        }
        return cv;
    }
    if (const auto* lit = std::get_if<MapLitExpr>(&e->node); lit != nullptr && attr_spec_ != nullptr) {
        const Type* type = check_expr(e, res, expected_ty);
        if (type == nullptr) return std::nullopt;
        ConstVal entries;
        entries.type = type;
        for (const auto& entry : lit->entries) {
            for (const auto& [expr, to] : {std::pair{entry.key.get(), type->key}, std::pair{entry.val.get(), type->val}}) {
                auto value = eval_const_as(expr, to, res, report_error);
                if (!value || value->type != to) return std::nullopt;
                entries.struct_fields.push_back(std::move(*value));
            }
        }
        ConstVal cv;
        cv.type = type;
        cv.object = std::make_shared<StaticObject>(StaticObject{std::move(entries), StaticObject::Kind::Map});
        return cv;
    }
    if (const auto* call = std::get_if<CallExpr>(&e->node)) {
        if (auto cty = try_check_comptime_call(*call, e, res)) {
            if (*cty == nullptr) return std::nullopt; // reported
            res.expr_types[e] = *cty;
            if (auto cit = res.comptime_expr_values.find(e); cit != res.comptime_expr_values.end()) {
                return cit->second;
            }
        }
        if (auto rc = res.calls.find(call); rc != res.calls.end()) {
            const bool is_size = rc->second.kind == ResolvedCall::Kind::IntrinsicSizeOf;
            if (is_size || rc->second.kind == ResolvedCall::Kind::IntrinsicAlignOf) {
                const auto layout = sema_detail::layout_of(res.func_sigs.at(rc->second.func).type_args[0]);
                return make_int_const(res.types.i64_t(), is_size ? layout.size : layout.align);
            }
        }
        if (auto rc = res.calls.find(call);
            attr_spec_ != nullptr && rc != res.calls.end() && rc->second.kind == ResolvedCall::Kind::EnumConstruct) {
            const Type* type = rc->second.conversion_target;
            const size_t variant = rc->second.iface_method_index;
            const Type* payload_type = type->enum_info->variants[variant].payload;
            auto payload = eval_const_as(call->args[0].get(), payload_type, res, report_error);
            if (!payload || payload->type != payload_type) return std::nullopt;
            ConstVal cv = enum_variant_const(type, variant);
            cv.payload = std::make_shared<ConstVal>(std::move(*payload));
            return cv;
        }
        if (const auto* fe = std::get_if<FieldExpr>(&call->callee->node);
            fe != nullptr && fe->field == "name" && call->args.empty() && !call->spread) {
            if (auto base_cv = eval_const_expr(fe->base.get(), nullptr, res, false)) {
                if (base_cv->type != nullptr && base_cv->type->is_enum() &&
                    !base_cv->type->enum_info->methods.contains("name") &&
                    !generic_methods_.contains(std::make_pair(base_cv->type, std::string("name")))) {
                    if (auto idx = enum_variant_index(*base_cv)) {
                        ConstVal cv;
                        cv.type = res.types.string_t();
                        cv.str_val = base_cv->type->enum_info->variants[*idx].name;
                        res.calls[call] = ResolvedCall{ResolvedCall::Kind::BuiltinEnumName, nullptr, false, false,
                                                       base_cv->type};
                        res.comptime_expr_values[e] = cv;
                        res.expr_types[e] = res.types.string_t();
                        return cv;
                    }
                }
            }
        }
        if (const auto* id = std::get_if<IdentExpr>(&call->callee->node)) {
            const Type* conv_target = res.types.lookup_builtin(id->name);
            if (conv_target != nullptr &&
                (conv_target->is_void() || conv_target->is_interface() || conv_target->is_any())) {
                conv_target = nullptr;
            }
            if (!conv_target) {
                for (auto it = type_param_scopes_.rbegin(); it != type_param_scopes_.rend(); ++it) {
                    if (auto found = it->find(id->name); found != it->end()) {
                        conv_target = found->second;
                        break;
                    }
                }
            }
            if (conv_target != nullptr && conv_target->is_plain_numeric() && call->args.size() == 1) {
                auto arg_cv = eval_const_expr(call->args[0].get(), conv_target, res, report_error);
                if (!arg_cv) return std::nullopt;
                ConstVal out;
                if (convert_const_numeric(*arg_cv, conv_target, out)) {
                    res.calls[call] = ResolvedCall{ResolvedCall::Kind::Conversion, nullptr, false, false, conv_target};
                    res.expr_types[e] = conv_target;
                    return out;
                }
            }
        }
    }

    if (report_error) {
        diag_.report_error(e->span, "expression is not a compile-time constant");
    }
    return std::nullopt;
}

namespace {

// Adds the objects that value refers to, and those that they refer to.
void collect_static_objects(const ConstVal& value, std::unordered_set<const StaticObject*>& seen,
                            std::vector<std::shared_ptr<const StaticObject>>& out) {
    for (const ConstVal& field : value.struct_fields) collect_static_objects(field, seen, out);
    if (value.payload != nullptr) collect_static_objects(*value.payload, seen, out);
    if (value.object != nullptr && seen.insert(value.object.get()).second) {
        out.push_back(value.object);
        collect_static_objects(value.object->init, seen, out);
    }
}

} // namespace

void TypeChecker::check_attrs(const std::vector<AttrSpec>& specs, std::vector<AttrInstance>& out,
                              SemaResult& res, AttrTarget target, const Type* annotated) {
    out.clear();
    if (specs.empty()) return;
    // A generic struct is instantiated wherever it is used, so names local to that place must not apply
    PackageScopeGuard scope_guard(*this, current_pkg_id_, res);
    std::unordered_set<const Type*> seen;
    struct SpecGuard {
        TypeChecker& tc;
        const AttrSpec* spec = tc.attr_spec_;
        size_t depth = tc.attr_frame_depth_;
        ~SpecGuard() {
            tc.attr_spec_ = spec;
            tc.attr_frame_depth_ = depth;
        }
    } spec_guard{*this};
    for (const auto& spec : specs) {
        attr_spec_ = &spec;
        attr_frame_depth_ = func_frames_.size();
        const auto* slit = std::get_if<StructLitExpr>(&spec.value->node);
        const Type* attr_ty = slit != nullptr ? check_struct_lit(*slit, spec.span, res)
                                              : check_attr_call(*spec.value, annotated, res);
        if (attr_ty == nullptr) {
            continue;
        }
        if (!attr_ty->is_struct() || !attr_ty->struct_info->is_attr) {
            diag_.report_error(spec.span,
                               std::format("type '{}' is not an 'attr' struct (declare with 'attr type ... struct')",
                                           attr_ty->name));
            continue;
        }
        const std::string& attr_pkg = res.packages[attr_ty->struct_info->owner_pkg_id].std_package_path;
        if (target != AttrTarget::Function && (attr_pkg == "hint" || (attr_pkg == "source" && attr_ty->struct_info->name == "TrackCaller"))) {
            diag_.report_error(spec.span, std::format("attribute '@{}' only applies to functions", attr_ty->name));
            continue;
        }
        if ((target == AttrTarget::Enum || target == AttrTarget::Alias) && attr_pkg == "unsafe") {
            diag_.report_error(spec.span, std::format("attribute '@{}' only applies to structs", attr_ty->name));
            continue;
        }
        if (!seen.insert(attr_ty).second) {
            diag_.report_error(spec.span,
                               std::format("duplicate attribute '@{}'", attr_ty->name));
            continue;
        }
        auto cv = slit != nullptr ? eval_const_expr(spec.value.get(), attr_ty, res, true)
                                  : eval_attr_call(*spec.value, annotated, res);
        if (!cv) {
            continue;
        }
        std::unordered_set<const StaticObject*> objects;
        collect_static_objects(*cv, objects, res.static_objects);
        out.push_back(AttrInstance{attr_ty, std::move(*cv)});
    }
}

namespace {

// Adds the attributes in nearer to attrs, where they replace those of the same type.
void add_nearer_attrs(std::vector<AttrInstance>& attrs, std::vector<AttrInstance> nearer) {
    std::erase_if(attrs, [&](const AttrInstance& a) {
        return std::ranges::any_of(nearer, [&](const AttrInstance& n) { return n.type == a.type; });
    });
    std::ranges::move(nearer, std::back_inserter(attrs));
}

} // namespace

const std::vector<AttrInstance>& TypeChecker::type_attrs(const Type* type, SemaResult& res) {
    static const std::vector<AttrInstance> none;
    // While those of a package are collected, a function only gets here for a type that is complete.
    if (!attrs_incomplete_pkg_ || func_frames_.empty()) check_pending_instance_attrs(res);
    if (type->is_enum()) return type->enum_info->attrs;
    if (type->is_struct()) return type->struct_info->attrs;
    return none;
}

std::vector<AttrInstance> TypeChecker::alias_attrs(const TypeExpr* te, SemaResult& res) {
    const auto* named = std::get_if<NamedTypeExpr>(&te->node);
    if (named == nullptr) return {};
    size_t pkg_id = current_pkg_id_;
    if (!named->pkg_alias.empty()) {
        const auto dep_id = lookup_import(named->pkg_alias);
        if (!dep_id) return {};
        pkg_id = *dep_id;
    } else if (std::ranges::any_of(type_param_scopes_, [&](const auto& s) { return s.contains(named->name); })) {
        return {};
    }

    const PackageSema& pkg = res.packages[pkg_id];
    const TypeAliasDecl* decl = nullptr;
    const Type* target = nullptr;
    std::vector<const Type*> type_args;
    if (auto it = pkg.type_aliases.find(named->name); it != pkg.type_aliases.end()) {
        decl = it->second;
        target = resolve_type_alias(pkg_id, decl, te->span, res);
        if (target == nullptr) return {}; // after an error, such as a cycle
    } else if (auto git = pkg.generic_type_aliases.find(named->name); git != pkg.generic_type_aliases.end()) {
        decl = git->second;
        for (const auto& arg : named->type_args) type_args.push_back(resolve_type_expr(arg.get(), res));
        if (std::ranges::contains(type_args, nullptr)) return {};
        target = instantiate_generic_alias(pkg_id, named->name, type_args, te->span, res);
        if (target == nullptr) return {};
    } else {
        return {};
    }

    const auto key = std::make_pair(decl, type_args);
    if (auto it = alias_attrs_.find(key); it != alias_attrs_.end()) return it->second;

    std::vector<AttrInstance> attrs;
    {
        const std::unordered_map<std::string, size_t>* imports = nullptr;
        if (auto it = pkg.decl_file_imports.find(decl); it != pkg.decl_file_imports.end()) imports = it->second;
        DiagnosticEngine::FileScope file_scope(diag_, declaration_file(decl));
        sema_detail::ContextGuard guard(current_pkg_id_, pkg_id, current_file_imports_, imports, type_param_scopes_);
        std::unordered_map<std::string, const Type*> bindings;
        for (size_t i = 0; i < type_args.size(); ++i) {
            bindings.emplace(decl->type_params[i].name, type_args[i]);
        }
        type_param_scopes_.push_back(std::move(bindings));
        PackageScopeGuard scope_guard(*this, pkg_id, res);
        attrs = alias_attrs(decl->target.get(), res);
        std::vector<AttrInstance> own;
        check_attrs(decl->attrs, own, res, AttrTarget::Alias, target);
        add_nearer_attrs(attrs, std::move(own));
    }
    alias_attrs_.emplace(key, attrs);
    return attrs;
}

void TypeChecker::check_struct_attrs(const StructDecl& decl, const Type* type, SemaResult& res) {
    StructInfo& info = *type->struct_info;
    check_attrs(decl.attrs, info.attrs, res, AttrTarget::Struct, type);
    apply_packed_attr(type, decl.span, res);
    for (const auto& f : decl.fields) {
        const auto fit = info.field_map.find(f.name);
        if (fit == info.field_map.end()) continue;
        std::vector<AttrInstance> attrs = alias_attrs(f.type.get(), res);
        std::vector<AttrInstance> own;
        check_attrs(f.attrs, own, res, AttrTarget::Field, info.fields[fit->second].type);
        add_nearer_attrs(attrs, std::move(own));
        info.fields[fit->second].attrs = std::move(attrs);
    }
}

void TypeChecker::check_declared_attrs(const File& file, SemaResult& res) {
    const PackageSema& pkg = res.packages[current_pkg_id_];
    for (const auto& decl : file.decls) {
        if (const auto* st = std::get_if<StructDecl>(&decl.node)) {
            // Has no entry for a generic struct, or one whose name was already taken.
            if (struct_decl_infos_.contains(st)) check_struct_attrs(*st, pkg.named_structs.at(st->name), res);
        } else if (const auto* en = std::get_if<EnumDecl>(&decl.node)) {
            if (auto it = pkg.named_enums.find(en->name); it != pkg.named_enums.end()) {
                check_attrs(en->attrs, it->second->enum_info->attrs, res, AttrTarget::Enum, it->second);
            }
        } else if (const auto* ta = std::get_if<TypeAliasDecl>(&decl.node)) {
            if (auto it = pkg.type_aliases.find(ta->name); it != pkg.type_aliases.end() && it->second == ta) {
                NamedTypeExpr name;
                name.name = ta->name;
                const TypeExpr alias{ta->span, std::move(name)};
                (void)alias_attrs(&alias, res);
            }
        } else if (const auto* fn = std::get_if<FuncDecl>(&decl.node)) {
            check_func_hints(*fn, res);
        }
    }
}

void TypeChecker::add_instance_attrs(PendingInstanceAttrs instance, SemaResult& res) {
    if (defer_instance_attrs_) {
        pending_instance_attrs_.push_back(std::move(instance));
    } else {
        check_instance_attrs(std::move(instance), res);
    }
}

void TypeChecker::check_instance_attrs(PendingInstanceAttrs instance, SemaResult& res) {
    const void* decl = instance.struct_decl != nullptr ? static_cast<const void*>(instance.struct_decl)
                                                       : static_cast<const void*>(instance.enum_decl);
    DiagnosticEngine::FileScope file_scope(diag_, declaration_file(decl));
    sema_detail::ContextGuard guard(current_pkg_id_, instance.pkg_id, current_file_imports_, instance.file_imports,
                                    type_param_scopes_);
    type_param_scopes_.push_back(std::move(instance.type_bindings));
    PackageScopeGuard scope_guard(*this, instance.pkg_id, res);
    if (instance.struct_decl != nullptr) {
        check_struct_attrs(*instance.struct_decl, instance.type, res);
    } else {
        check_attrs(instance.enum_decl->attrs, instance.type->enum_info->attrs, res, AttrTarget::Enum, instance.type);
    }
}

void TypeChecker::check_pending_instance_attrs(SemaResult& res) {
    while (!pending_instance_attrs_.empty()) {
        PendingInstanceAttrs instance = std::move(pending_instance_attrs_.back());
        pending_instance_attrs_.pop_back();
        check_instance_attrs(std::move(instance), res);
    }
}

void TypeChecker::check_comptime_if(const ComptimeIfStmt& cif, const Stmt& stmt, SemaResult& res) {
    auto cond_cv = eval_const_expr(cif.cond.get(), res.types.bool_t(), res, true);
    bool taken = false;
    if (cond_cv) {
        if (!cond_cv->type || !cond_cv->type->is_bool()) {
            diag_.report_error(cif.cond->span,
                               std::format("comptime if condition must be 'bool', got '{}'",
                                           cond_cv->type ? cond_cv->type->name : "<err>"));
        } else {
            taken = cond_cv->bool_val;
        }
    }
    res.comptime_if_taken[&stmt] = taken;
    if (taken) {
        check_block(*cif.then_block, res);
    } else if (cif.else_stmt) {
        check_stmt(*cif.else_stmt, res);
    }
}

void TypeChecker::for_each_comptime_item(const ComptimeRange& range, const std::string& var, SemaResult& res,
                                         const std::function<void()>& body) {
    using Kind = ComptimeRange::Kind;
    std::vector<AttrInstance> attrs;
    if (range.kind == Kind::FieldAttrs) {
        const auto field = lookup_comptime_field(range.field);
        if (!field || field->is_variant) {
            diag_.report_error(range.span, std::format("'{}.attrs()' requires a field bound by 'comptime for ... := "
                                                       "range fields_of<T>()'", range.field));
            return;
        }
        if (!can_read_attrs(field->struct_type, range.span, "attrs")) return;
        attrs = field->struct_type->struct_info->fields[field->field_index].attrs;
    } else {
        const Type* target_ty = resolve_type_expr(range.target_type.get(), res);
        if (target_ty == nullptr) return;
        if (range.kind == Kind::TypeAttrs) {
            if (!can_read_attrs(target_ty, range.span, "attrs_of")) return;
            attrs = type_attrs(target_ty, res);
        } else {
            const bool is_variants = range.kind == Kind::Variants;
            if (is_variants ? !target_ty->is_enum() : !target_ty->is_user_struct()) {
                diag_.report_error(range.target_type->span,
                                   std::format("{}<T>() requires {} type, got '{}'",
                                               is_variants ? "variants_of" : "fields_of",
                                               is_variants ? "an enum" : "a struct", target_ty->name));
                return;
            }
            if (!is_variants && !attrs_incomplete_pkg_) check_pending_instance_attrs(res);
            const size_t count = is_variants ? target_ty->enum_info->variants.size()
                                             : target_ty->struct_info->fields.size();
            for (size_t i = 0; i < count; ++i) {
                comptime_field_scopes_.push_back({{var, ComptimeFieldBinding{target_ty, i, is_variants}}});
                body();
                comptime_field_scopes_.pop_back();
            }
            return;
        }
    }
    for (const AttrInstance& attr : attrs) {
        push_scope();
        if (var != "_") {
            scopes_.back()[var] = VarEntry{.type = attr.type, .is_const = true, .is_comptime_item = true};
            const_value_scopes_.back()[var] = attr.value;
        }
        // Hides a field or variant of the same name in an enclosing loop.
        comptime_field_scopes_.push_back({{var, ComptimeFieldBinding{}}});
        body();
        comptime_field_scopes_.pop_back();
        pop_scope();
    }
}

void TypeChecker::check_comptime_for(const ComptimeForStmt& cfor, const Stmt& stmt, SemaResult& res) {
    auto& unrolled = res.comptime_unrolled_blocks[&stmt];
    unrolled.clear();
    for_each_comptime_item(cfor.range, cfor.var, res, [&] {
        auto blk = clone_block(cfor.body.get());
        check_block(*blk, res);
        unrolled.push_back(std::move(blk));
    });
}

std::optional<const Type*> TypeChecker::try_check_comptime_field(
    const FieldExpr& field, const Expr* field_expr, SemaResult& res) {
    const auto* id = std::get_if<IdentExpr>(&field.base->node);
    if (id == nullptr) {
        return std::nullopt;
    }
    auto binding = lookup_comptime_field(id->name);
    if (!binding) {
        return std::nullopt;
    }
    if (binding->is_variant) {
        const EnumInfo* einfo = binding->struct_type->enum_info;
        const EnumVariantInfo& ev = einfo->variants[binding->field_index];
        if (field.field == "name") {
            ConstVal cv;
            cv.type = res.types.string_t();
            cv.str_val = ev.name;
            res.comptime_expr_values[field_expr] = std::move(cv);
            return res.types.string_t();
        }
        if (field.field == "has_payload") {
            ConstVal cv;
            cv.type = res.types.bool_t();
            cv.bool_val = (ev.payload != nullptr);
            res.comptime_expr_values[field_expr] = std::move(cv);
            return res.types.bool_t();
        }
        if (field.field == "value") {
            if (ev.payload != nullptr) {
                diag_.report_error(field_expr->span,
                                   std::format("variant '{}' of enum '{}' carries a payload, so it has no constant value",
                                               ev.name, einfo->name));
                return nullptr;
            }
            res.comptime_expr_values[field_expr] = enum_variant_const(binding->struct_type, binding->field_index);
            return binding->struct_type;
        }
        diag_.report_error(field_expr->span,
                           std::format("compile-time variant '{}' has no property '{}'", id->name, field.field));
        return nullptr;
    }
    const StructFieldInfo& sf = binding->struct_type->struct_info->fields[binding->field_index];
    if (field.field == "name") {
        ConstVal cv;
        cv.type = res.types.string_t();
        cv.str_val = sf.name;
        res.comptime_expr_values[field_expr] = std::move(cv);
        return res.types.string_t();
    }
    if (field.field == "is_pub") {
        ConstVal cv;
        cv.type = res.types.bool_t();
        cv.bool_val = sf.is_public;
        res.comptime_expr_values[field_expr] = std::move(cv);
        return res.types.bool_t();
    }
    diag_.report_error(field_expr->span,
                       std::format("compile-time field '{}' has no property '{}'", id->name, field.field));
    return nullptr;
}

std::optional<const Type*> TypeChecker::try_check_comptime_call(
    const CallExpr& call, const Expr* call_expr, SemaResult& res) {
    if (const auto* gi = std::get_if<GenericInstExpr>(&call.callee->node)) {
        if (const auto* id = std::get_if<IdentExpr>(&gi->target->node)) {
            if (!is_comptime_predicate_name(id->name)) {
                return std::nullopt;
            }
            if (!call.args.empty()) {
                diag_.report_error(call_expr->span,
                                   std::format("comptime builtin '{}' takes 0 value arguments", id->name));
                return nullptr;
            }
            if (id->name == "is_same" || id->name == "implements" ||
                id->name == "has_attr" || id->name == "type_attr") {
                if (gi->type_args.size() != 2) {
                    diag_.report_error(call_expr->span,
                                       std::format("comptime builtin '{}' expects 2 type arguments", id->name));
                    return nullptr;
                }
                const Type* t1 = resolve_type_expr(gi->type_args[0].get(), res);
                const Type* t2 = resolve_type_expr(gi->type_args[1].get(), res);
                if (!t1 || !t2) return nullptr;

                if (id->name == "is_same") {
                    ConstVal cv;
                    cv.type = res.types.bool_t();
                    cv.bool_val = (t1 == t2);
                    res.comptime_expr_values[call_expr] = std::move(cv);
                    return res.types.bool_t();
                }
                if (id->name == "implements") {
                    if (!t2->is_interface()) {
                        diag_.report_error(gi->type_args[1]->span,
                                           std::format("implements<T, I> requires an interface as second type argument, got '{}'",
                                                       t2->name));
                        return nullptr;
                    }
                    ConstVal cv;
                    cv.type = res.types.bool_t();
                    cv.bool_val = satisfies_interface(t1, t2, res);
                    res.comptime_expr_values[call_expr] = std::move(cv);
                    return res.types.bool_t();
                }
                if (!t2->is_struct() || !t2->struct_info->is_attr) {
                    diag_.report_error(gi->type_args[1]->span,
                                       std::format("'{}' requires an 'attr' struct type, got '{}'", id->name, t2->name));
                    return nullptr;
                }
                if (!can_read_attrs(t1, call_expr->span, id->name)) return nullptr;
                const AttrInstance* found = nullptr;
                for (const auto& a : type_attrs(t1, res)) {
                    if (a.type == t2) {
                        found = &a;
                        break;
                    }
                }
                if (id->name == "has_attr") {
                    ConstVal cv;
                    cv.type = res.types.bool_t();
                    cv.bool_val = (found != nullptr);
                    res.comptime_expr_values[call_expr] = std::move(cv);
                    return res.types.bool_t();
                }
                ConstVal cv = found ? found->value : make_zero_const_val(t2);
                res.comptime_expr_values[call_expr] = std::move(cv);
                return t2;
            }

            if (gi->type_args.size() != 1) {
                diag_.report_error(call_expr->span,
                                   std::format("comptime builtin '{}' expects 1 type argument", id->name));
                return nullptr;
            }
            const Type* t = resolve_type_expr(gi->type_args[0].get(), res);
            if (!t) return nullptr;
            ConstVal cv;
            cv.type = res.types.bool_t();
            cv.bool_val = eval_type_predicate(id->name, t);
            res.comptime_expr_values[call_expr] = std::move(cv);
            return res.types.bool_t();
        }

        if (const auto* fe = std::get_if<FieldExpr>(&gi->target->node)) {
            const auto* base_id = std::get_if<IdentExpr>(&fe->base->node);
            if (!base_id) return std::nullopt;
            auto binding = lookup_comptime_field(base_id->name);
            if (!binding) return std::nullopt;
            if (binding->is_variant) {
                diag_.report_error(call.callee->span,
                                   std::format("compile-time variant '{}' has no generic method '{}'",
                                               base_id->name, fe->field));
                return nullptr;
            }
            if (fe->field != "has_attr" && fe->field != "attr") {
                diag_.report_error(call.callee->span,
                                   std::format("compile-time field '{}' has no generic method '{}'",
                                               base_id->name, fe->field));
                return nullptr;
            }
            if (!call.args.empty()) {
                diag_.report_error(call_expr->span,
                                   std::format("comptime method '{}' takes 0 value arguments", fe->field));
                return nullptr;
            }
            if (gi->type_args.size() != 1) {
                diag_.report_error(call_expr->span,
                                   std::format("comptime method '{}' expects 1 type argument", fe->field));
                return nullptr;
            }
            const Type* attr_ty = resolve_type_expr(gi->type_args[0].get(), res);
            if (!attr_ty) return nullptr;
            if (!attr_ty->is_struct() || !attr_ty->struct_info->is_attr) {
                diag_.report_error(gi->type_args[0]->span,
                                   std::format("'{}' requires an 'attr' struct type, got '{}'",
                                               fe->field, attr_ty->name));
                return nullptr;
            }
            if (!can_read_attrs(binding->struct_type, call_expr->span, fe->field)) return nullptr;
            const StructFieldInfo& sf = binding->struct_type->struct_info->fields[binding->field_index];
            const AttrInstance* found = nullptr;
            for (const auto& a : sf.attrs) {
                if (a.type == attr_ty) {
                    found = &a;
                    break;
                }
            }
            if (fe->field == "has_attr") {
                ConstVal cv;
                cv.type = res.types.bool_t();
                cv.bool_val = (found != nullptr);
                res.comptime_expr_values[call_expr] = std::move(cv);
                return res.types.bool_t();
            }
            ConstVal cv = found ? found->value : make_zero_const_val(attr_ty);
            res.comptime_expr_values[call_expr] = std::move(cv);
            return attr_ty;
        }
        return std::nullopt;
    }

    if (const auto* fe = std::get_if<FieldExpr>(&call.callee->node)) {
        const auto* base_id = std::get_if<IdentExpr>(&fe->base->node);
        if (!base_id) return std::nullopt;
        auto binding = lookup_comptime_field(base_id->name);
        if (!binding) return std::nullopt;
        if (binding->is_variant) {
            diag_.report_error(call.callee->span,
                               std::format("compile-time variant '{}' has no method '{}'",
                                           base_id->name, fe->field));
            return nullptr;
        }
        if (fe->field != "get" && fe->field != "ptr") {
            diag_.report_error(call.callee->span,
                               std::format("compile-time field '{}' has no method '{}'",
                                           base_id->name, fe->field));
            return nullptr;
        }
        if (call.args.size() != 1) {
            diag_.report_error(call_expr->span,
                               std::format("'{}.{}' expects exactly 1 argument", base_id->name, fe->field));
            return nullptr;
        }
        const StructInfo* sinfo = binding->struct_type->struct_info;
        const StructFieldInfo& sf = sinfo->fields[binding->field_index];
        if (sinfo->owner_pkg_id != current_pkg_id_ && !sf.is_public) {
            diag_.report_error(call_expr->span,
                               std::format("cannot access private field '{}' of struct '{}'",
                                           sf.name, sinfo->name));
            return nullptr;
        }
        const Type* arg_ty = check_expr(call.args[0].get(), res);
        if (!arg_ty) return nullptr;
        const Type* ptr_struct_ty = res.types.ptr_to(binding->struct_type);
        bool auto_deref = false;
        if (arg_ty == ptr_struct_ty) {
            auto_deref = true;
        } else if (arg_ty == binding->struct_type) {
            auto_deref = false;
            if (fe->field == "ptr") {
                if (!is_addressable(call.args[0].get(), res)) {
                    diag_.report_error(call.args[0]->span,
                                       "cannot take address of non-addressable struct value in 'ptr'");
                    return nullptr;
                }
                note_address_taken(call.args[0].get(), res);
            }
        } else {
            diag_.report_error(call.args[0]->span,
                               std::format("'{}.{}' expects '{}' or '{}', got '{}'",
                                           base_id->name, fe->field,
                                           binding->struct_type->name, ptr_struct_ty->name, arg_ty->name));
            return nullptr;
        }
        bool is_ptr_access = (fe->field == "ptr");
        if (is_ptr_access && sinfo->is_packed && !sema_detail::is_byte_aligned(sf.type)) {
            diag_.report_error(call_expr->span,
                               std::format("cannot take address of field '{}' in packed struct '{}'",
                                           sf.name, sinfo->name));
            return nullptr;
        }
        res.comptime_field_access[call_expr] = ComptimeFieldAccess{
            binding->struct_type, binding->field_index, is_ptr_access, auto_deref};
        return is_ptr_access ? res.types.ptr_to(sf.type) : sf.type;
    }

    return std::nullopt;
}

} // namespace baf_lang
