#include "sema/typechecker_internal.hpp"

#include <algorithm>
#include <format>

namespace baf_lang {

namespace sema_detail {

namespace {

bool check_syscall_sig(const FuncDecl& fn, const FuncSig& sig, size_t arg_count) noexcept {
    if (fn.params.size() != 1 + arg_count) return false;
    if (fn.params[0].is_variadic || sig.params[0] == nullptr || sig.params[0]->kind != TypeKind::I64) {
        return false;
    }
    for (size_t i = 1; i < fn.params.size(); ++i) {
        if (fn.params[i].is_variadic || sig.params[i] == nullptr || sig.params[i]->kind != TypeKind::U64) {
            return false;
        }
    }
    return sig.return_type != nullptr && sig.return_type->kind == TypeKind::I64;
}

// Checks an instance of a one-type-parameter 'unsafe' intrinsic.
void check_unsafe_intrinsic(DiagnosticEngine& diag, const FuncDecl& fn, const FuncSig& sig,
                            ResolvedCall::Kind kind) {
    using Kind = ResolvedCall::Kind;
    if (kind == Kind::IntrinsicBitCast) {
        // Sizes and references are checked at each use, once types are complete.
        const bool ok = sig.type_args.size() == 2 && sig.params.size() == 1 &&
                        sig.params[0] == sig.type_args[1] && sig.return_type == sig.type_args[0];
        if (!ok) {
            diag.report_error(fn.span, "intrinsic 'unsafe.bit_cast' must have signature "
                                       "'bit_cast<To, From>(value From) To'");
        }
        return;
    }
    if (kind == Kind::IntrinsicStrFrom) return; // Only std/unsafe declares it.
    const Type* t = sig.type_args.size() == 1 ? sig.type_args[0] : nullptr;
    const Type* ret = sig.return_type;
    if ((kind == Kind::IntrinsicFuncAddr || kind == Kind::IntrinsicFuncFrom) && t != nullptr && !t->is_func()) {
        diag.report_error(fn.span, std::format("'unsafe.{}' requires a function type, got '{}'", fn.name, t->name));
        return;
    }
    const auto param = [&](size_t i) { return sig.params[i]; };
    const auto is_kind = [](const Type* ty, TypeKind k) { return ty != nullptr && ty->kind == k; };
    const size_t n = sig.params.size();
    bool ok = false;
    std::string_view expected;
    switch (kind) {
    case Kind::IntrinsicSizeOf:
    case Kind::IntrinsicAlignOf:
        expected = "<T>() i64";
        ok = n == 0 && is_kind(ret, TypeKind::I64);
        break;
    case Kind::IntrinsicRefAddr:
        expected = "<T>(ref *T) u64";
        ok = n == 1 && is_kind(param(0), TypeKind::Pointer) && param(0)->elem == t &&
             is_kind(ret, TypeKind::U64);
        break;
    case Kind::IntrinsicRefFrom:
        expected = "<T>(addr u64) *T";
        ok = n == 1 && is_kind(param(0), TypeKind::U64) && is_kind(ret, TypeKind::Pointer) && ret->elem == t;
        break;
    case Kind::IntrinsicSliceFrom:
        expected = "<T>(addr u64, len i64) []T";
        ok = n == 2 && is_kind(param(0), TypeKind::U64) && is_kind(param(1), TypeKind::I64) &&
             is_kind(ret, TypeKind::Slice) && ret->elem == t;
        break;
    case Kind::IntrinsicFuncAddr:
        expected = "<F>(f F) u64";
        ok = n == 1 && param(0) == t && is_kind(ret, TypeKind::U64);
        break;
    case Kind::IntrinsicFuncFrom:
        expected = "<F>(code u64, env u64) F";
        ok = n == 2 && is_kind(param(0), TypeKind::U64) && is_kind(param(1), TypeKind::U64) && ret == t;
        break;
    case Kind::IntrinsicSliceDataAddr:
        expected = "<T>(s []T) u64";
        ok = n == 1 && is_kind(param(0), TypeKind::Slice) && param(0)->elem == t &&
             is_kind(ret, TypeKind::U64);
        break;
    case Kind::IntrinsicRawLoad:
    case Kind::IntrinsicRawLoadUnaligned:
        expected = "<T>(addr u64) T";
        ok = n == 1 && is_kind(param(0), TypeKind::U64) && ret == t;
        break;
    default:
        expected = "<T>(addr u64, value T) void";
        ok = n == 2 && is_kind(param(0), TypeKind::U64) && param(1) == t && is_kind(ret, TypeKind::Void);
        break;
    }
    if (t == nullptr || !ok) {
        diag.report_error(fn.span, std::format("intrinsic 'unsafe.{0}' must have signature '{0}{1}'",
                                               fn.name, expected));
    }
}

void check_atomic_intrinsic(DiagnosticEngine& diag, const FuncDecl& fn, const FuncSig& sig,
                            ResolvedCall::Kind kind) {
    using Kind = ResolvedCall::Kind;
    const Type* t = sig.type_args.size() == 1 ? sig.type_args[0] : nullptr;
    const auto is_kind = [](const Type* ty, TypeKind k) { return ty != nullptr && ty->kind == k; };
    size_t values = 0;
    size_t orders = 1;
    bool returns_ok = false;
    std::string_view expected;
    switch (kind) {
    case Kind::IntrinsicAtomicLoad:
        expected = "<T>(ptr *T, order i64) T";
        returns_ok = sig.return_type == t;
        break;
    case Kind::IntrinsicAtomicStore:
        expected = "<T>(ptr *T, value T, order i64) void";
        values = 1;
        returns_ok = is_kind(sig.return_type, TypeKind::Void);
        break;
    case Kind::IntrinsicAtomicCompareAndSwap:
        expected = "<T>(ptr *T, expected T, desired T, success i64, failure i64) bool";
        values = 2;
        orders = 2;
        returns_ok = is_kind(sig.return_type, TypeKind::Bool);
        break;
    case Kind::IntrinsicAtomicFence:
        expected = "(order i64) void";
        returns_ok = is_kind(sig.return_type, TypeKind::Void);
        break;
    case Kind::IntrinsicAtomicSpinHint:
        expected = "() void";
        orders = 0;
        returns_ok = is_kind(sig.return_type, TypeKind::Void);
        break;
    default:
        expected = "<T>(ptr *T, value T, order i64) T";
        values = 1;
        returns_ok = sig.return_type == t;
        break;
    }
    const size_t pointers = kind == Kind::IntrinsicAtomicFence || kind == Kind::IntrinsicAtomicSpinHint ? 0 : 1;
    bool ok = returns_ok && (t != nullptr) == (pointers == 1) && sig.params.size() == pointers + values + orders;
    for (size_t i = 0; ok && i < sig.params.size(); ++i) {
        const Type* param = sig.params[i];
        ok = i < pointers            ? is_kind(param, TypeKind::Pointer) && param->elem == t
             : i < pointers + values ? param == t
                                     : is_kind(param, TypeKind::I64);
    }
    if (!ok) {
        diag.report_error(fn.span, std::format("intrinsic 'atomic.{0}' must have signature '{0}{1}'",
                                               fn.name, expected));
    }
}

} // namespace

std::optional<ResolvedCall::Kind> classify_intrinsic(const PackageSema& pkg, const FuncDecl& fn) noexcept {
    if (!fn.is_intrinsic) return std::nullopt;
    if (pkg.std_package_path == "fmt") {
        if (fn.name == "printf") return ResolvedCall::Kind::BuiltinFmtPrintf;
        if (fn.name == "sprintf") return ResolvedCall::Kind::BuiltinFmtSprintf;
    }
    if (pkg.std_package_path == "math") {
        if (fn.name == "sqrt_f64") return ResolvedCall::Kind::IntrinsicSqrtF64;
        if (fn.name == "mul_high") return ResolvedCall::Kind::IntrinsicMulHigh;
        if (fn.name == "add_high") return ResolvedCall::Kind::IntrinsicAddHigh;
        if (fn.name == "leading_zeros") return ResolvedCall::Kind::IntrinsicLeadingZeros;
        if (fn.name == "trailing_zeros") return ResolvedCall::Kind::IntrinsicTrailingZeros;
        if (fn.name == "count_ones") return ResolvedCall::Kind::IntrinsicCountOnes;
    }
    if (pkg.std_package_path == "crypto/subtle") {
        if (fn.name == "mask") return ResolvedCall::Kind::IntrinsicSecretMask;
        if (fn.name == "clear") return ResolvedCall::Kind::IntrinsicClearSecret;
        if (fn.name == "clear_value") return ResolvedCall::Kind::IntrinsicClearSecretValue;
    }
    if (pkg.std_package_path == "sys") {
        if (fn.name == "syscall1") return ResolvedCall::Kind::IntrinsicSyscall1;
        if (fn.name == "syscall3") return ResolvedCall::Kind::IntrinsicSyscall3;
        if (fn.name == "syscall6") return ResolvedCall::Kind::IntrinsicSyscall6;
        if (fn.name == "str_data_addr") return ResolvedCall::Kind::IntrinsicStrDataAddr;
        if (fn.name == "slice_data_addr") return ResolvedCall::Kind::IntrinsicSliceDataAddr;
    }
    if (pkg.std_package_path == "task" && fn.name == "start_task") {
        return ResolvedCall::Kind::IntrinsicTaskStart;
    }
    if (pkg.std_package_path == "unsafe") {
        if (fn.name == "size_of") return ResolvedCall::Kind::IntrinsicSizeOf;
        if (fn.name == "align_of") return ResolvedCall::Kind::IntrinsicAlignOf;
        if (fn.name == "ref_addr") return ResolvedCall::Kind::IntrinsicRefAddr;
        if (fn.name == "slice_addr") return ResolvedCall::Kind::IntrinsicSliceDataAddr;
        if (fn.name == "str_from_bytes") return ResolvedCall::Kind::IntrinsicStrFromBytes;
        if (fn.name == "raw_load") return ResolvedCall::Kind::IntrinsicRawLoad;
        if (fn.name == "raw_store") return ResolvedCall::Kind::IntrinsicRawStore;
        if (fn.name == "raw_load_unaligned") return ResolvedCall::Kind::IntrinsicRawLoadUnaligned;
        if (fn.name == "raw_store_unaligned") return ResolvedCall::Kind::IntrinsicRawStoreUnaligned;
        if (fn.name == "ref_from") return ResolvedCall::Kind::IntrinsicRefFrom;
        if (fn.name == "str_from") return ResolvedCall::Kind::IntrinsicStrFrom;
        if (fn.name == "slice_from") return ResolvedCall::Kind::IntrinsicSliceFrom;
        if (fn.name == "func_addr") return ResolvedCall::Kind::IntrinsicFuncAddr;
        if (fn.name == "func_from") return ResolvedCall::Kind::IntrinsicFuncFrom;
        if (fn.name == "bit_cast") return ResolvedCall::Kind::IntrinsicBitCast;
    }
    if (pkg.std_package_path == "runtime") {
        if (fn.name == "thread_word") return ResolvedCall::Kind::IntrinsicThreadWord;
        if (fn.name == "set_thread_word") return ResolvedCall::Kind::IntrinsicSetThreadWord;
        if (fn.name == "frame_address") return ResolvedCall::Kind::IntrinsicFrameAddress;
        if (fn.name == "trap") return ResolvedCall::Kind::IntrinsicTrap;
        if (fn.name == "key_bits") return ResolvedCall::Kind::IntrinsicKeyBits;
        if (fn.name == "key_hash") return ResolvedCall::Kind::IntrinsicKeyHash;
        if (fn.name == "key_eq") return ResolvedCall::Kind::IntrinsicKeyEq;
        if (fn.name == "mul_high") return ResolvedCall::Kind::IntrinsicMulHigh;
    }
    if (pkg.std_package_path == "simd") return ResolvedCall::Kind::IntrinsicSimd;
    if (pkg.std_package_path == "source") {
        if (fn.name == "here") return ResolvedCall::Kind::IntrinsicSourceHere;
        if (fn.name == "caller") return ResolvedCall::Kind::IntrinsicSourceCaller;
    }
    if (pkg.std_package_path == "hint") {
        if (fn.name == "likely") return ResolvedCall::Kind::IntrinsicLikely;
        if (fn.name == "unlikely") return ResolvedCall::Kind::IntrinsicUnlikely;
    }
    if (pkg.std_package_path == "atomic") {
        if (fn.name == "load") return ResolvedCall::Kind::IntrinsicAtomicLoad;
        if (fn.name == "store") return ResolvedCall::Kind::IntrinsicAtomicStore;
        if (fn.name == "swap") return ResolvedCall::Kind::IntrinsicAtomicSwap;
        if (fn.name == "add") return ResolvedCall::Kind::IntrinsicAtomicAdd;
        if (fn.name == "compare_and_swap") return ResolvedCall::Kind::IntrinsicAtomicCompareAndSwap;
        if (fn.name == "fence") return ResolvedCall::Kind::IntrinsicAtomicFence;
        if (fn.name == "spin_hint") return ResolvedCall::Kind::IntrinsicAtomicSpinHint;
    }
    return std::nullopt;
}

bool is_byte_aligned(const Type* ty) noexcept {
    if (ty == nullptr) return true; // already diagnosed
    if (ty->is_array()) return is_byte_aligned(ty->elem);
    if (ty->is_struct()) {
        if (ty->struct_info->is_packed) return true;
        for (const auto& field : ty->struct_info->fields) {
            if (!is_byte_aligned(field.type)) return false;
        }
        return true;
    }
    return ty->is_bool() || (ty->is_integer() && ty->bit_width() == 8);
}

TypeLayout layout_of(const Type* ty) noexcept {
    if (ty == nullptr) return {}; // already diagnosed
    switch (ty->kind) {
    case TypeKind::Bool:
        return {1, 1};
    case TypeKind::String:
    case TypeKind::Func:
    case TypeKind::Interface:
    case TypeKind::Any:
        return {16, 8};
    case TypeKind::Slice:
        return {24, 8};
    case TypeKind::Array: {
        const TypeLayout elem = layout_of(ty->elem);
        return {elem.size * ty->array_len, elem.align};
    }
    case TypeKind::Struct: {
        const StructInfo& info = *ty->struct_info;
        if (info.is_vector) return {16, 16};
        TypeLayout out;
        const auto round_up = [](uint64_t size, uint64_t align) { return (size + align - 1) / align * align; };
        for (const auto& field : info.fields) {
            const TypeLayout f = layout_of(field.type);
            const uint64_t align = info.is_packed ? 1 : f.align;
            out.size = round_up(out.size, align) + f.size;
            out.align = std::max(out.align, align);
        }
        out.size = round_up(out.size, out.align);
        return out;
    }
    default:
        if (ty->is_numeric()) {
            const uint64_t bytes = ty->bit_width() / 8;
            return {bytes, bytes};
        }
        return {8, 8}; // pointers and maps
    }
}

ResolvedCall::Kind direct_call_kind(const PackageSema& pkg, const FuncDecl& fn) noexcept {
    return classify_intrinsic(pkg, fn).value_or(ResolvedCall::Kind::DirectFunc);
}

namespace {

bool contains_array(const Type* ty) {
    if (ty == nullptr) return false;
    if (ty->is_array()) return true;
    if (ty->is_struct()) {
        for (const auto& field : ty->struct_info->fields) {
            if (contains_array(field.type)) return true;
        }
    }
    if (ty->is_tuple()) {
        for (const Type* elem : ty->tuple_elems) {
            if (contains_array(elem)) return true;
        }
    }
    return false;
}

// Reports whether C code can take or return a value of this type as a single scalar.
bool is_c_scalar(const Type* ty) {
    if (ty == nullptr) return true; // already diagnosed
    if (ty->is_struct()) {
        const auto& fields = ty->struct_info->fields;
        return !ty->struct_info->is_packed && fields.size() == 1 && is_c_scalar(fields[0].type);
    }
    return ty->is_numeric() || ty->is_bool() || ty->is_pointer();
}

} // namespace

void validate_func_params_and_intrinsic(DiagnosticEngine& diag, const PackageSema& pkg_sema,
                                      const FuncDecl& fn, FuncSig& sig) {
    sig.is_intrinsic = fn.is_intrinsic;
    // Code outside Baf receives these, and Baf passes a large array by reference.
    if ((fn.is_extern || fn.is_exported) &&
        (std::ranges::any_of(sig.params, contains_array) || contains_array(sig.return_type))) {
        diag.report_error(fn.span, std::format("'extern' function '{}' cannot take or return an array", fn.name));
    }
    if (!fn.library.empty()) {
        for (size_t i = 0; i < fn.params.size(); ++i) {
            if (!is_c_scalar(sig.params[i])) {
                diag.report_error(fn.params[i].span,
                                  std::format("function '{}' from library '{}' cannot take a '{}'; pass numbers, bools and pointers",
                                              fn.name, fn.library, sig.params[i]->name));
            }
        }
        if (sig.return_type != nullptr && !sig.return_type->is_void() && !is_c_scalar(sig.return_type)) {
            diag.report_error(fn.span, std::format("function '{}' from library '{}' cannot return a '{}'",
                                                   fn.name, fn.library, sig.return_type->name));
        }
    }
    if (fn.is_asm && pkg_sema.std_package_path.empty()) {
        diag.report_error(fn.span, "'asm' functions are reserved for the standard library");
    }
    if (fn.is_exported) {
        // Only this package is compiled into every program without an import.
        if (pkg_sema.std_package_path != "runtime") {
            diag.report_error(fn.span, "'extern' functions with a body are reserved for the standard library's 'runtime' package");
        } else if (!fn.name.starts_with("baf_") && fn.name != "memcpy" && fn.name != "memmove" &&
                   fn.name != "memset" && fn.name != "memcmp") {
            diag.report_error(fn.span, std::format("exported function '{}' must have a name that starts with 'baf_'", fn.name));
        }
    }
    for (size_t i = 0; i < fn.params.size(); ++i) {
        const Param& p = fn.params[i];
        const Type* pty = sig.params[i];
        if (p.is_variadic) {
            sig.is_variadic = true;
            if (fn.is_extern || fn.is_exported) {
                diag.report_error(p.span, "'extern' functions cannot have a variadic parameter");
            }
        }
        if (pty && pty->is_void()) {
            diag.report_error(p.span, "parameter cannot have type 'void'");
        } else if (pty && pty->is_tuple()) {
            diag.report_error(p.span, "parameter cannot have tuple type");
        }
    }
    if (fn.is_intrinsic) {
        auto kind = classify_intrinsic(pkg_sema, fn);
        if (!kind) {
            diag.report_error(fn.span, std::format("unknown compiler intrinsic '{}'", fn.name));
            return;
        }
        if (*kind == ResolvedCall::Kind::IntrinsicStrFromBytes) {
            const bool ok = fn.type_params.empty() && sig.params.size() == 1 && !fn.params[0].is_variadic &&
                            sig.params[0] != nullptr && sig.params[0]->is_slice() &&
                            sig.params[0]->elem != nullptr && sig.params[0]->elem->kind == TypeKind::U8 &&
                            sig.return_type != nullptr && sig.return_type->is_string();
            if (!ok) {
                diag.report_error(fn.span, "intrinsic 'unsafe.str_from_bytes' must have signature 'str_from_bytes(b []u8) str'");
            }
            return;
        }
        if (pkg_sema.std_package_path == "unsafe") {
            check_unsafe_intrinsic(diag, fn, sig, *kind);
            return;
        }
        if (pkg_sema.std_package_path == "atomic") {
            check_atomic_intrinsic(diag, fn, sig, *kind);
            return;
        }
        if (*kind == ResolvedCall::Kind::IntrinsicKeyBits) {
            const Type* key = sig.type_args.size() == 1 ? sig.type_args[0] : nullptr;
            if (key == nullptr || !key->is_comparable() || key->is_string() || key->is_payload_enum() ||
                key->is_array() || sig.params.size() != 1 || sig.params[0] != key || sig.return_type == nullptr ||
                sig.return_type->kind != TypeKind::U64) {
                diag.report_error(fn.span, "intrinsic 'runtime.key_bits' must have signature "
                                           "'key_bits<K comparable>(key K) u64' and a scalar or pointer key");
            }
            return;
        }
        if (*kind == ResolvedCall::Kind::IntrinsicKeyHash) {
            const Type* key = sig.type_args.size() == 1 ? sig.type_args[0] : nullptr;
            if (key == nullptr || !key->is_comparable() || key->is_string() || sig.params.size() != 2 ||
                sig.params[0] != key || sig.params[1] == nullptr || sig.params[1]->kind != TypeKind::U64 ||
                sig.return_type == nullptr || sig.return_type->kind != TypeKind::U64) {
                diag.report_error(fn.span, "intrinsic 'runtime.key_hash' must have signature "
                                           "'key_hash<K comparable>(key K, seed u64) u64'");
            }
            return;
        }
        if (*kind == ResolvedCall::Kind::IntrinsicKeyEq) {
            const Type* key = sig.type_args.size() == 1 ? sig.type_args[0] : nullptr;
            if (key == nullptr || !key->is_comparable() || key->is_string() || sig.params.size() != 2 ||
                sig.params[0] != key || sig.params[1] != key || sig.return_type == nullptr ||
                !sig.return_type->is_bool()) {
                diag.report_error(fn.span, "intrinsic 'runtime.key_eq' must have signature "
                                           "'key_eq<K comparable>(a K, b K) bool'");
            }
            return;
        }
        if (*kind == ResolvedCall::Kind::IntrinsicClearSecret || *kind == ResolvedCall::Kind::IntrinsicClearSecretValue) {
            const Type* t = sig.type_args.size() == 1 ? sig.type_args[0] : nullptr;
            const bool slice = *kind == ResolvedCall::Kind::IntrinsicClearSecret;
            const auto param_kind = slice ? TypeKind::Slice : TypeKind::Pointer;
            if (t == nullptr || t->is_void() || contains_traced_refs(t) || sig.params.size() != 1 ||
                sig.params[0] == nullptr || sig.params[0]->kind != param_kind || sig.params[0]->elem != t ||
                sig.return_type == nullptr || !sig.return_type->is_void()) {
                diag.report_error(fn.span, std::format("intrinsic 'subtle.{}' requires {} of a type without garbage-collected references",
                                                       fn.name, slice ? "a slice" : "a pointer"));
            }
            return;
        }
        if (!fn.type_params.empty()) {
            diag.report_error(fn.span, std::format("intrinsic '{}' cannot be generic", fn.name));
            return;
        }
        switch (*kind) {
        case ResolvedCall::Kind::BuiltinFmtPrintf:
        case ResolvedCall::Kind::BuiltinFmtSprintf: {
            const bool returns_string = *kind == ResolvedCall::Kind::BuiltinFmtSprintf;
            bool ok = fn.params.size() == 2 &&
                      sig.params[0] != nullptr && sig.params[0]->is_string() &&
                      fn.params[1].is_variadic &&
                      sig.params[1] != nullptr && sig.params[1]->is_slice() && sig.params[1]->elem->is_any() &&
                      sig.return_type != nullptr &&
                      (returns_string ? sig.return_type->is_string() : sig.return_type->is_void());
            if (!ok) {
                diag.report_error(fn.span,
                                  std::format("intrinsic 'fmt.{}' must have signature '(format str, args ...any){}'",
                                              fn.name, returns_string ? " str" : " void"));
            }
            break;
        }
        case ResolvedCall::Kind::IntrinsicSqrtF64: {
            bool ok = fn.params.size() == 1 && !fn.params[0].is_variadic &&
                      sig.params[0] != nullptr && sig.params[0]->kind == TypeKind::F64 &&
                      sig.return_type != nullptr && sig.return_type->kind == TypeKind::F64;
            if (!ok) {
                diag.report_error(fn.span, "intrinsic 'math.sqrt_f64' must have signature '(x f64) f64'");
            }
            break;
        }
        case ResolvedCall::Kind::IntrinsicLikely:
        case ResolvedCall::Kind::IntrinsicUnlikely: {
            const auto is_bool = [](const Type* ty) { return ty != nullptr && ty->is_bool(); };
            if (sig.params.size() != 1 || fn.params[0].is_variadic || !is_bool(sig.params[0]) ||
                !is_bool(sig.return_type)) {
                diag.report_error(fn.span,
                                  std::format("intrinsic 'hint.{}' must have signature '(cond bool) bool'", fn.name));
            }
            break;
        }
        case ResolvedCall::Kind::IntrinsicSourceHere:
        case ResolvedCall::Kind::IntrinsicSourceCaller: {
            const Type* ret = sig.return_type;
            if (!sig.params.empty() || ret == nullptr || !ret->is_struct() || ret->struct_info->name != "Location") {
                diag.report_error(fn.span,
                                  std::format("intrinsic 'source.{}' must have signature '() Location'", fn.name));
            }
            break;
        }
        case ResolvedCall::Kind::IntrinsicMulHigh:
        case ResolvedCall::Kind::IntrinsicAddHigh: {
            const auto is_u64 = [](const Type* ty) { return ty != nullptr && ty->kind == TypeKind::U64; };
            if (sig.params.size() != 2 || !is_u64(sig.params[0]) || !is_u64(sig.params[1]) || !is_u64(sig.return_type)) {
                diag.report_error(fn.span, std::format("intrinsic '{}' must have signature '(a u64, b u64) u64'", fn.name));
            }
            break;
        }
        case ResolvedCall::Kind::IntrinsicSecretMask:
            if (sig.params.size() != 1 || sig.params[0] == nullptr || sig.params[0]->kind != TypeKind::U64 ||
                sig.return_type == nullptr || sig.return_type->kind != TypeKind::U64) {
                diag.report_error(fn.span, "intrinsic 'subtle.mask' must have signature '(choice u64) u64'");
            }
            break;
        case ResolvedCall::Kind::IntrinsicSyscall1:
            if (!check_syscall_sig(fn, sig, 1)) {
                diag.report_error(fn.span, "intrinsic 'sys.syscall1' must have signature '(num i64, a1 u64) i64'");
            }
            break;
        case ResolvedCall::Kind::IntrinsicSyscall3:
            if (!check_syscall_sig(fn, sig, 3)) {
                diag.report_error(fn.span, "intrinsic 'sys.syscall3' must have signature '(num i64, a1 u64, a2 u64, a3 u64) i64'");
            }
            break;
        case ResolvedCall::Kind::IntrinsicSyscall6:
            if (!check_syscall_sig(fn, sig, 6)) {
                diag.report_error(fn.span, "intrinsic 'sys.syscall6' must have signature '(num i64, a1 u64, a2 u64, a3 u64, a4 u64, a5 u64, a6 u64) i64'");
            }
            break;
        case ResolvedCall::Kind::IntrinsicStrDataAddr: {
            bool ok = fn.params.size() == 1 && !fn.params[0].is_variadic &&
                      sig.params[0] != nullptr && sig.params[0]->is_string() &&
                      sig.return_type != nullptr && sig.return_type->kind == TypeKind::U64;
            if (!ok) {
                diag.report_error(fn.span, "intrinsic 'sys.str_data_addr' must have signature '(s str) u64'");
            }
            break;
        }
        case ResolvedCall::Kind::IntrinsicSliceDataAddr: {
            bool ok = fn.params.size() == 1 && !fn.params[0].is_variadic &&
                      sig.params[0] != nullptr && sig.params[0]->is_slice() &&
                      sig.params[0]->elem != nullptr && sig.params[0]->elem->kind == TypeKind::U8 &&
                      sig.return_type != nullptr && sig.return_type->kind == TypeKind::U64;
            if (!ok) {
                diag.report_error(fn.span, "intrinsic 'sys.slice_data_addr' must have signature '(s []u8) u64'");
            }
            break;
        }
        case ResolvedCall::Kind::IntrinsicTaskStart: {
            bool ok = fn.params.size() == 4 &&
                      !fn.params[0].is_variadic && !fn.params[1].is_variadic &&
                      !fn.params[2].is_variadic && !fn.params[3].is_variadic &&
                      sig.params[0] != nullptr && sig.params[0]->kind == TypeKind::U64 &&
                      sig.params[1] != nullptr && sig.params[1]->is_pointer() &&
                      sig.params[2] != nullptr && sig.params[2]->kind == TypeKind::Func &&
                      sig.params[2]->func_params.empty() &&
                      sig.params[2]->func_return != nullptr && sig.params[2]->func_return->is_interface() &&
                      sig.params[3] != nullptr && sig.params[3]->kind == TypeKind::Func &&
                      sig.params[3]->func_params.size() == 2 &&
                      sig.params[3]->func_params[0] == sig.params[1] &&
                      sig.params[3]->func_params[1] == sig.params[2] &&
                      sig.params[3]->func_return != nullptr && sig.params[3]->func_return->is_void() &&
                      sig.return_type != nullptr && sig.return_type->is_void();
            if (!ok) {
                diag.report_error(fn.span, "intrinsic 'task.start_task' must have signature '(cancel u64, state *T, f fn() error, runner fn(*T, fn() error) void) void'");
            }
            break;
        }
        default:
            break;
        }
    }
}

} // namespace sema_detail

using sema_detail::is_untyped_int_lit;

// Checks the operand type and memory orderings of a call to an 'atomic' intrinsic.
// Records each ordering as a compile-time value for code generation.
void TypeChecker::check_atomic_call(const CallExpr& call, const Expr* call_expr, SemaResult& res) {
    using Kind = ResolvedCall::Kind;
    using enum AtomicOrdering;
    const auto it = res.calls.find(&call);
    if (it == res.calls.end() || it->second.kind < Kind::IntrinsicAtomicLoad ||
        it->second.kind > Kind::IntrinsicAtomicFence) {
        return;
    }
    const Kind kind = it->second.kind;
    const FuncDecl& fn = *it->second.func;
    const FuncSig& sig = res.func_sigs.at(&fn);
    if (call.args.size() != sig.params.size()) return; // already diagnosed

    if (!sig.type_args.empty()) {
        const Type* type = sig.type_args[0];
        if (!type->is_integer() && (!type->is_bool() || kind == Kind::IntrinsicAtomicAdd)) {
            diag_.report_error(call_expr->span,
                               std::format("'atomic.{}' requires an integer{} type, got '{}'", fn.name,
                                           kind == Kind::IntrinsicAtomicAdd ? "" : " or bool", type->name));
        }
    }
    const size_t first_order = call.args.size() - (kind == Kind::IntrinsicAtomicCompareAndSwap ? 2 : 1);
    for (size_t i = first_order; i < call.args.size(); ++i) {
        const Expr* arg = call.args[i].get();
        auto value = eval_const_expr(arg, res.types.i64_t(), res, false);
        if (!value || value->type != res.types.i64_t() || value->i64_val < static_cast<int64_t>(Relaxed) ||
            value->i64_val > static_cast<int64_t>(SequentiallyConsistent)) {
            diag_.report_error(arg->span, "memory ordering must be a constant such as 'atomic.acquire'");
            continue;
        }
        const auto order = static_cast<AtomicOrdering>(value->i64_val);
        const bool cas_failure = kind == Kind::IntrinsicAtomicCompareAndSwap && i > first_order;
        const bool only_reads = kind == Kind::IntrinsicAtomicLoad || cas_failure;
        if ((only_reads && (order == Release || order == AcquireRelease)) ||
            (kind == Kind::IntrinsicAtomicStore && (order == Acquire || order == AcquireRelease)) ||
            (kind == Kind::IntrinsicAtomicFence && order == Relaxed)) {
            constexpr std::string_view names[] = {"relaxed", "acquire", "release", "acq_rel", "seq_cst"};
            diag_.report_error(arg->span, std::format("'atomic.{}' cannot use '{}' ordering{}", fn.name,
                                                      names[value->i64_val], cas_failure ? " on failure" : ""));
            continue;
        }
        res.comptime_expr_values[arg] = std::move(*value);
    }
}

const Type* TypeChecker::check_fmt_call(const CallExpr& call, const Expr* call_expr, ResolvedCall::Kind kind,
                                       SemaResult& res) {
    const bool returns_string = kind == ResolvedCall::Kind::BuiltinFmtSprintf;
    const char* name = returns_string ? "fmt.sprintf" : "fmt.printf";
    const Type* ret_ty = returns_string ? res.types.string_t() : res.types.void_t();
    if (call.spread) {
        // The format and a spread []any, whose values are formatted by their dynamic types.
        spread_checked_.insert(&call);
        const Type* any_slice = res.types.slice_of(res.types.any_t());
        if (call.args.size() != 2) {
            diag_.report_error(call_expr->span,
                               std::format("{} takes a format and one '...' slice of 'any', got {} arguments", name,
                                           call.args.size()));
            return ret_ty;
        }
        const Type* fmt_ty = check_expr(call.args[0].get(), res, res.types.string_t());
        if (fmt_ty && !fmt_ty->is_string()) {
            diag_.report_error(call.args[0]->span,
                               std::format("first argument to '{}' must be 'str', got '{}'", name, fmt_ty->name));
        }
        const Type* args_ty = check_expr(call.args[1].get(), res, any_slice);
        if (args_ty && args_ty != any_slice) {
            diag_.report_error(call.args[1]->span,
                               std::format("{} can only spread a '[]any', got '{}'", name, args_ty->name));
        }
        res.calls[&call] = ResolvedCall{kind, nullptr, false, false, nullptr};
        return ret_ty;
    }
    if (call.args.empty()) {
        diag_.report_error(call_expr->span,
                           std::format("{} requires at least 1 format string argument", name));
        return ret_ty;
    }
    const Type* fmt_ty = check_expr(call.args[0].get(), res, res.types.string_t());
    if (fmt_ty && !fmt_ty->is_string()) {
        diag_.report_error(call.args[0]->span,
                           std::format("first argument to '{}' must be 'str', got '{}'", name, fmt_ty->name));
    }

    auto is_supported = [](const Type* ty) -> bool {
        return ty->is_integer() || ty->is_float() || ty->is_bool() || ty->is_string();
    };

    if (const auto* fmt_lit = std::get_if<StringLitExpr>(&call.args[0]->node)) {
        std::vector<char> verbs;
        const std::string& fstr = fmt_lit->value;
        for (size_t pos = 0; pos < fstr.size();) {
            if (fstr[pos] != '%') {
                ++pos;
                continue;
            }
            ++pos;
            if (pos >= fstr.size()) {
                diag_.report_error(call.args[0]->span,
                                   std::format("{} format string has trailing '%'", name));
                break;
            }
            if (fstr[pos] == '%') {
                ++pos;
                continue;
            }
            while (pos < fstr.size() &&
                   (fstr[pos] == '-' || fstr[pos] == '+' || fstr[pos] == ' ' ||
                    fstr[pos] == '#' || fstr[pos] == '0')) {
                ++pos;
            }
            while (pos < fstr.size() && fstr[pos] >= '0' && fstr[pos] <= '9') {
                ++pos;
            }
            if (pos < fstr.size() && fstr[pos] == '.') {
                ++pos;
                while (pos < fstr.size() && fstr[pos] >= '0' && fstr[pos] <= '9') {
                    ++pos;
                }
            }
            if (pos >= fstr.size()) {
                diag_.report_error(call.args[0]->span,
                                   std::format("incomplete format specifier in {}", name));
                break;
            }
            char v = fstr[pos++];
            if (v != 's' && v != 'd' && v != 'u' && v != 'x' && v != 'X' &&
                v != 'f' && v != 'g' && v != 't' && v != 'v') {
                diag_.report_error(call.args[0]->span,
                                   std::format("unsupported format specifier '%{}' in {}", v, name));
                continue;
            }
            verbs.push_back(v);
        }

        if (call.args.size() - 1 != verbs.size()) {
            diag_.report_error(call_expr->span,
                               std::format("{} format expects {} argument(s), got {}",
                                           name, verbs.size(), call.args.size() - 1));
        }

        for (size_t i = 1; i < call.args.size(); ++i) {
            const Type* hint = nullptr;
            if (i - 1 < verbs.size() && verbs[i - 1] == 'u' &&
                is_untyped_int_lit(call.args[i].get())) {
                hint = res.types.u64_t();
            }
            const Type* aty = check_expr(call.args[i].get(), res, hint);
            if (!aty) continue;
            if (!is_supported(aty)) {
                diag_.report_error(
                    call.args[i]->span,
                    std::format("{} argument {} has unsupported type '{}' (expected number, bool, or str)",
                                name, i + 1, aty->name));
                continue;
            }
            if (i - 1 < verbs.size()) {
                char v = verbs[i - 1];
                bool ok = true;
                switch (v) {
                case 's': ok = aty->is_string(); break;
                case 'd':
                case 'x':
                case 'X': ok = aty->is_integer(); break;
                case 'u': ok = aty->is_unsigned(); break;
                case 'f':
                case 'g': ok = aty->is_float(); break;
                case 't': ok = aty->is_bool(); break;
                case 'v': ok = true; break;
                default: break;
                }
                if (!ok) {
                    diag_.report_error(
                        call.args[i]->span,
                        std::format("format specifier '%{}' in {} is incompatible with argument of type '{}'",
                                    v, name, aty->name));
                }
            }
        }
    } else {
        for (size_t i = 1; i < call.args.size(); ++i) {
            const Type* aty = check_expr(call.args[i].get(), res);
            if (aty && !is_supported(aty)) {
                diag_.report_error(
                    call.args[i]->span,
                    std::format("{} argument {} has unsupported type '{}' (expected number, bool, or str)",
                                name, i + 1, aty->name));
            }
        }
    }

    res.calls[&call] = ResolvedCall{kind, nullptr, false, false, nullptr};
    return ret_ty;
}

} // namespace baf_lang
