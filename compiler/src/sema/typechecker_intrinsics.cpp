#include "sema/typechecker_internal.hpp"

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

} // namespace

std::optional<ResolvedCall::Kind> classify_intrinsic(const PackageSema& pkg, const FuncDecl& fn) noexcept {
    if (!fn.is_intrinsic) return std::nullopt;
    if (pkg.std_package_path == "fmt") {
        if (fn.name == "printf") return ResolvedCall::Kind::BuiltinFmtPrintf;
        if (fn.name == "sprintf") return ResolvedCall::Kind::BuiltinFmtSprintf;
    }
    if (pkg.std_package_path == "math" && fn.name == "sqrt_f64") {
        return ResolvedCall::Kind::IntrinsicSqrtF64;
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
    return std::nullopt;
}

void validate_func_params_and_intrinsic(DiagnosticEngine& diag, const PackageSema& pkg_sema,
                                      const FuncDecl& fn, FuncSig& sig) {
    sig.is_intrinsic = fn.is_intrinsic;
    for (size_t i = 0; i < fn.params.size(); ++i) {
        const Param& p = fn.params[i];
        const Type* pty = sig.params[i];
        if (p.is_variadic) {
            sig.is_variadic = true;
            if (!fn.is_intrinsic) {
                diag.report_error(p.span, "variadic parameters are currently only supported on intrinsic functions");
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
        switch (*kind) {
        case ResolvedCall::Kind::BuiltinFmtPrintf:
        case ResolvedCall::Kind::BuiltinFmtSprintf: {
            const bool returns_string = *kind == ResolvedCall::Kind::BuiltinFmtSprintf;
            bool ok = fn.params.size() == 2 &&
                      sig.params[0] != nullptr && sig.params[0]->is_string() &&
                      fn.params[1].is_variadic &&
                      sig.params[1] != nullptr && sig.params[1]->is_any() &&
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

const Type* TypeChecker::check_fmt_call(const CallExpr& call, const Expr* call_expr, ResolvedCall::Kind kind,
                                       SemaResult& res) {
    const bool returns_string = kind == ResolvedCall::Kind::BuiltinFmtSprintf;
    const char* name = returns_string ? "fmt.sprintf" : "fmt.printf";
    const Type* ret_ty = returns_string ? res.types.string_t() : res.types.void_t();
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
