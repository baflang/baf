#pragma once

#include "sema/typechecker.hpp"

namespace baf_lang::sema_detail {

struct ContextGuard {
    size_t& pkg_ref;
    size_t saved_pkg;
    const std::unordered_map<std::string, size_t>*& imp_ref;
    const std::unordered_map<std::string, size_t>* saved_imp;
    std::vector<std::unordered_map<std::string, const Type*>>& tp_ref;
    size_t saved_tp_size;

    ContextGuard(size_t& pkg_r, size_t new_pkg,
                 const std::unordered_map<std::string, size_t>*& imp_r,
                 const std::unordered_map<std::string, size_t>* new_imp,
                 std::vector<std::unordered_map<std::string, const Type*>>& tp_r)
        : pkg_ref(pkg_r), saved_pkg(pkg_r),
          imp_ref(imp_r), saved_imp(imp_r),
          tp_ref(tp_r), saved_tp_size(tp_r.size()) {
        pkg_ref = new_pkg;
        imp_ref = new_imp;
    }

    ~ContextGuard() {
        pkg_ref = saved_pkg;
        imp_ref = saved_imp;
        tp_ref.resize(saved_tp_size);
    }
};

std::optional<ResolvedCall::Kind> classify_intrinsic(const PackageSema& pkg, const FuncDecl& fn) noexcept;
bool extract_generic_receiver(const Receiver& rec, std::string& out_struct_name,
                              std::vector<std::string>& out_param_names, bool& out_is_ptr);
// Instances of a generic method differ by the receiver's type arguments as well
// as the method's own.
std::vector<const Type*> method_cache_args(const Type& receiver,
                                           const std::vector<const Type*>& method_args);

// Reports whether ty holds references that the collector traces.
bool contains_traced_refs(const Type* ty);
// The number of words in a value of type ty that the collector traces,
// saturating at the largest uint64_t.
uint64_t traced_ref_count(const Type* ty);
// Reports whether ty is, or has a field that is, an array holding traced references.
bool has_traced_array(const Type* ty);

// Reports whether every address is suitably aligned for a value of type ty.
bool is_byte_aligned(const Type* ty) noexcept;

struct TypeLayout {
    uint64_t size = 0;
    uint64_t align = 1;
};

// The size and alignment of ty. They match what LLVM computes for the supported
// targets, which are all 64-bit.
TypeLayout layout_of(const Type* ty) noexcept;

ConstVal make_int_const(const Type* ty, uint64_t raw_val);
// Converts a numeric constant as a conversion does at runtime. Returns false if either type is not numeric.
bool convert_const_numeric(const ConstVal& src, const Type* dst_ty, ConstVal& out);
// Folds an integer operation with the wrapping and shift behavior it has at
// runtime. Operands are sign- or zero-extended to 64 bits. Returns nullopt and
// sets error if the operation is invalid.
std::optional<ConstVal> fold_int_binary(TokenKind op, const Type* ty, uint64_t a, uint64_t b,
                                        std::string_view& error);

// Restores the arguments a call was written with, after an earlier check packed them.
void unpack_variadic_args(const CallExpr& call);

// The call kind for a direct call to fn, which belongs to pkg.
ResolvedCall::Kind direct_call_kind(const PackageSema& pkg, const FuncDecl& fn) noexcept;

void validate_func_params_and_intrinsic(DiagnosticEngine& diag, const PackageSema& pkg_sema,
                                      const FuncDecl& fn, FuncSig& sig);
void validate_interface_method_param(DiagnosticEngine& diag, const Param& p, const Type* pty);

inline bool is_untyped_int_lit(const Expr* e) noexcept {
    return e != nullptr && std::holds_alternative<IntLitExpr>(e->node);
}

inline bool is_untyped_float_lit(const Expr* e) noexcept {
    return e != nullptr && std::holds_alternative<FloatLitExpr>(e->node);
}

// Reports whether e is a `{...}` written without its type. The parser makes one a
// nameless StructLitExpr; shape_untyped_lit may turn it into a slice literal.
inline bool is_untyped_brace_lit(const Expr* e) noexcept {
    if (e == nullptr) return false;
    if (const auto* st = std::get_if<StructLitExpr>(&e->node)) return st->type_name.empty();
    if (const auto* sl = std::get_if<SliceLitExpr>(&e->node)) return sl->elem_type == nullptr;
    return false;
}

inline bool is_nil_lit(const Expr* e) noexcept {
    return e != nullptr && std::holds_alternative<NilExpr>(e->node);
}

inline bool is_nilable_type(const Type* ty) noexcept {
    return ty != nullptr &&
           (ty->is_pointer() || ty->is_slice() || ty->is_map() || ty->is_interface() || ty->is_func() || ty->is_any());
}

} // namespace baf_lang::sema_detail
