#include "sema/typechecker.hpp"

#include <format>
#include <type_traits>
#include <utility>

namespace baf_lang {

void TypeChecker::record_closure_capture(const std::string& name, const VarEntry& entry,
                                         size_t scope_idx, SemaResult& res) {
    if (scope_idx == 0 || func_frames_.empty()) {
        return; // Package-level globals do not need closure capture
    }
    if (entry.decl_node == nullptr) {
        return;
    }
    const auto& cur_frame = func_frames_.back();
    const bool crosses_func = scope_idx < cur_frame.scope_base;
    bool crosses_push_iter = false;
    for (const auto& pif : cur_frame.push_iter_frames) {
        if (scope_idx < pif.scope_base) {
            crosses_push_iter = true;
            break;
        }
    }
    if (!crosses_func && !crosses_push_iter) {
        return; // Local to the current function/closure/push-iterator body
    }
    size_t owner_frame = 0;
    for (size_t f = func_frames_.size(); f > 0; --f) {
        if (scope_idx >= func_frames_[f - 1].scope_base) {
            owner_frame = f - 1;
            break;
        }
    }
    res.escaped_vars.insert(entry.decl_node);
    for (size_t f = owner_frame; f < func_frames_.size(); ++f) {
        auto& frame = func_frames_[f];
        if (f > owner_frame && !frame.capture_index.contains(entry.decl_node)) {
            size_t cidx = frame.captures.size();
            frame.capture_index.emplace(entry.decl_node, cidx);
            frame.captures.push_back(ClosureCapture{name, entry.type, entry.decl_node});
        }
        for (auto& pif : frame.push_iter_frames) {
            if (scope_idx < pif.scope_base && !pif.capture_index.contains(entry.decl_node)) {
                size_t cidx = pif.captures.size();
                pif.capture_index.emplace(entry.decl_node, cidx);
                pif.captures.push_back(ClosureCapture{name, entry.type, entry.decl_node});
            }
        }
    }
}

// Reads the attributes of a function into its signature: those of std/hint and
// @source.TrackCaller. Functions take no other attributes.
void TypeChecker::check_func_hints(const FuncDecl& fn, SemaResult& res) {
    if (fn.attrs.empty()) return;
    std::vector<AttrInstance> attrs;
    check_attrs(fn.attrs, attrs, res, AttrTarget::Function, nullptr);
    auto sig = res.func_sigs.find(&fn);
    if (sig == res.func_sigs.end()) return;
    FuncHints& hints = sig->second.hints;
    for (const AttrInstance& attr : attrs) {
        const StructInfo& info = *attr.type->struct_info;
        const std::string& owner = res.packages[info.owner_pkg_id].std_package_path;
        if (owner == "source" && info.name == "TrackCaller") {
            if (fn.is_intrinsic) {
                diag_.report_error(fn.span, std::format("function '{}' is an intrinsic and cannot use "
                                                        "'@source.TrackCaller'", fn.name));
            } else if (fn.is_extern || fn.is_exported) {
                diag_.report_error(fn.span, std::format("function '{}' is 'extern' and cannot use "
                                                        "'@source.TrackCaller'", fn.name));
            } else {
                sig->second.track_caller = true;
            }
        } else if (owner == "runtime" && info.name == "NoSplitStack") {
            hints.no_split_stack = true;
        } else if (owner == "runtime" && info.name == "NoBuiltins") {
            hints.no_builtins = true;
        } else if (owner == "unsafe" && info.name == "NoEscape") {
            hints.no_escape = true;
        } else if (owner == "simd" && info.name == "Target") {
            hints.target_features = attr.value.struct_fields.at(0).str_val;
        } else if (owner != "hint") {
            diag_.report_error(fn.span, std::format("attribute '@{}' cannot be applied to a function; "
                                                    "functions only take the attributes of std/hint "
                                                    "and '@source.TrackCaller'",
                                                    attr.type->name));
        } else if (info.name == "Cold") {
            hints.cold = true;
        } else if (info.name == "NoInline") {
            hints.no_inline = true;
        } else if (info.name == "PreserveMost") {
            hints.preserve_most = true;
        }
    }
    const auto reject = [&](std::string_view reason) {
        diag_.report_error(fn.span, std::format("function '{}' {}", fn.name, reason));
        hints = {};
    };
    if (!hints.cold && !hints.no_inline && !hints.preserve_most) return;
    // The runtime agrees on its functions' conventions with the compiler.
    if (res.packages[sig->second.pkg_id].std_package_path == "runtime") return;
    if (fn.is_intrinsic) {
        reject("is an intrinsic and cannot take code generation hints");
    } else if (fn.is_extern && !fn.is_exported) {
        reject("is defined outside Baf and cannot take code generation hints");
    } else if (hints.cold && hints.no_inline) {
        reject("does not need '@hint.NoInline', because '@hint.Cold' already keeps it out of line");
    } else if (hints.preserve_most && fn.is_exported) {
        reject("is called from outside Baf and cannot use '@hint.PreserveMost'");
    } else if (hints.preserve_most && fn.receiver.has_value()) {
        reject("is a method and cannot use '@hint.PreserveMost'");
    } else if (hints.preserve_most && !fn.type_params.empty()) {
        reject("is generic and cannot use '@hint.PreserveMost'");
    }
}

// source.caller() reads the hidden location argument of a tracked function, which a closure does not have.
void TypeChecker::check_source_caller(const CallExpr& call, const SemaResult& res) {
    if (!func_frames_.empty() && func_frames_.back().closure != nullptr) {
        diag_.report_error(call.callee->span, "'source.caller()' cannot be called in a closure");
        return;
    }
    const bool tracked = current_func_ != nullptr && func_frames_.size() == 1 &&
                         res.func_sigs.at(current_func_).track_caller;
    if (!tracked) {
        diag_.report_error(call.callee->span, "'source.caller()' can only be called in a function "
                                              "annotated with '@source.TrackCaller'");
    }
}

void TypeChecker::check_function(const FuncDecl& fn, SemaResult& res) {
    FuncSig& sig = res.func_sigs.at(&fn);
    sig.source_file = diag_.file();
    func_states_[&fn] = FuncState::Checking;
    const size_t errors = error_count();
    const FuncDecl* outer_func = std::exchange(current_func_, &fn);
    FuncScopeFrame frame;
    frame.scope_base = scopes_.size();
    frame.return_type = sig.return_type;
    func_frames_.push_back(std::move(frame));

    push_scope();
    if (fn.receiver.has_value() && sig.receiver_type != nullptr) {
        declare_local(fn.receiver->name, sig.receiver_type, false, &fn.receiver.value(), fn.receiver->span,
                      res, fn.receiver->name_span, false);
    }
    for (size_t i = 0; i < fn.params.size(); ++i) {
        if (sig.params[i] != nullptr) {
            declare_local(fn.params[i].name, sig.params[i], false, &fn.params[i], fn.params[i].span,
                          res, fn.params[i].span, false);
        }
    }

    if (fn.body) {
        for (const auto& stmt : fn.body->stmts) {
            check_stmt(*stmt, res);
        }
        if (sig.return_type && !sig.return_type->is_void()) {
            bool returns = false;
            for (const auto& stmt : fn.body->stmts) {
                if (definitely_returns(stmt.get(), res)) {
                    returns = true;
                    break;
                }
            }
            if (!returns) {
                diag_.report_error(fn.span,
                                   std::format("missing return at end of function '{}'", fn.name));
            }
        }
    }

    pop_scope();
    func_frames_.pop_back();
    current_func_ = outer_func;
    func_states_[&fn] = error_count() == errors ? FuncState::Checked : FuncState::Failed;
    if (func_frames_.empty()) {
        // Codegen keeps escaped locals on the heap. Runtime-mode functions cannot allocate, so
        // the runtime-mode check rejects their large locals instead.
        if (!fn.is_runtime) {
            res.escaped_vars.insert(large_locals_.begin(), large_locals_.end());
        }
        large_locals_.clear();
    }
}

bool TypeChecker::check_error_propagation(SourceSpan span, const SemaResult& res) {
    auto& frame = func_frames_.back();
    // The error returns through every push-iterator loop around it.
    for (auto& pif : frame.push_iter_frames) {
        pif.may_return = true;
    }
    if (frame.infer_return_type && !frame.saw_return) {
        diag_.report_error(span, "cannot use 'try' in closure without an explicit return type");
        return false;
    }
    const Type* err_ty = res.types.error_t();
    const Type* ret = frame.return_type;
    const bool ret_has_err = ret == err_ty || (ret != nullptr && ret->is_tuple() && !ret->tuple_elems.empty() &&
                                               ret->tuple_elems.back() == err_ty);
    if (!ret_has_err) {
        diag_.report_error(span, "cannot use 'try' inside function whose return type does not end in 'error'");
        return false;
    }
    return true;
}

void TypeChecker::check_block(const BlockStmt& blk, SemaResult& res) {
    push_scope();
    for (const auto& s : blk.stmts) {
        check_stmt(*s, res);
    }
    pop_scope();
}

bool TypeChecker::expr_contains_unscoped_break(const Expr* expr, const SemaResult& res) const noexcept {
    if (expr == nullptr) return false;
    return std::visit([&](const auto& node) -> bool {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, UnaryExpr>) {
            return expr_contains_unscoped_break(node.operand.get(), res);
        } else if constexpr (std::is_same_v<T, BinaryExpr>) {
            return expr_contains_unscoped_break(node.lhs.get(), res) ||
                   expr_contains_unscoped_break(node.rhs.get(), res);
        } else if constexpr (std::is_same_v<T, CallExpr>) {
            if (expr_contains_unscoped_break(node.callee.get(), res)) return true;
            for (const auto& a : node.args) {
                if (expr_contains_unscoped_break(a.get(), res)) return true;
            }
            return false;
        } else if constexpr (std::is_same_v<T, FieldExpr>) {
            return expr_contains_unscoped_break(node.base.get(), res);
        } else if constexpr (std::is_same_v<T, IndexExpr>) {
            return expr_contains_unscoped_break(node.base.get(), res) ||
                   expr_contains_unscoped_break(node.index.get(), res);
        } else if constexpr (std::is_same_v<T, TryExpr>) {
            return expr_contains_unscoped_break(node.operand.get(), res);
        } else if constexpr (std::is_same_v<T, CatchExpr>) {
            if (expr_contains_unscoped_break(node.lhs.get(), res)) return true;
            for (const auto& s : node.handler->stmts) {
                if (contains_unscoped_break(s.get(), res)) return true;
            }
            return false;
        } else if constexpr (std::is_same_v<T, OrExpr>) {
            if (expr_contains_unscoped_break(node.lhs.get(), res)) return true;
            if (node.fallback_expr && expr_contains_unscoped_break(node.fallback_expr.get(), res)) return true;
            if (node.fallback_block) {
                for (const auto& s : node.fallback_block->stmts) {
                    if (contains_unscoped_break(s.get(), res)) return true;
                }
            }
            return false;
        } else {
            return false;
        }
    }, expr->node);
}

bool TypeChecker::contains_unscoped_break(const Stmt* stmt, const SemaResult& res) const noexcept {
    if (stmt == nullptr) return false;
    return std::visit([&](const auto& node) -> bool {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, BreakStmt>) {
            return true;
        } else if constexpr (std::is_same_v<T, ShortVarStmt>) {
            return expr_contains_unscoped_break(node.init.get(), res);
        } else if constexpr (std::is_same_v<T, VarStmt>) {
            return node.init && expr_contains_unscoped_break(node.init.get(), res);
        } else if constexpr (std::is_same_v<T, AssignStmt>) {
            return expr_contains_unscoped_break(node.target.get(), res) ||
                   expr_contains_unscoped_break(node.value.get(), res);
        } else if constexpr (std::is_same_v<T, MultiAssignStmt>) {
            for (const auto& v : node.values) {
                if (expr_contains_unscoped_break(v.get(), res)) return true;
            }
            return false;
        } else if constexpr (std::is_same_v<T, ReturnStmt>) {
            for (const auto& v : node.values) {
                if (expr_contains_unscoped_break(v.get(), res)) return true;
            }
            return false;
        } else if constexpr (std::is_same_v<T, ExprStmt>) {
            return expr_contains_unscoped_break(node.expr.get(), res);
        } else if constexpr (std::is_same_v<T, std::unique_ptr<BlockStmt>>) {
            for (const auto& s : node->stmts) {
                if (contains_unscoped_break(s.get(), res)) return true;
            }
            return false;
        } else if constexpr (std::is_same_v<T, IfStmt>) {
            if (node.init && contains_unscoped_break(node.init.get(), res)) return true;
            if (expr_contains_unscoped_break(node.cond.get(), res)) return true;
            for (const auto& s : node.then_block->stmts) {
                if (contains_unscoped_break(s.get(), res)) return true;
            }
            return node.else_stmt && contains_unscoped_break(node.else_stmt.get(), res);
        } else if constexpr (std::is_same_v<T, ComptimeIfStmt>) {
            auto it = res.comptime_if_taken.find(stmt);
            bool taken = (it != res.comptime_if_taken.end()) && it->second;
            if (taken) {
                for (const auto& s : node.then_block->stmts) {
                    if (contains_unscoped_break(s.get(), res)) return true;
                }
                return false;
            }
            return node.else_stmt && contains_unscoped_break(node.else_stmt.get(), res);
        } else if constexpr (std::is_same_v<T, ComptimeForStmt>) {
            auto it = res.comptime_unrolled_blocks.find(stmt);
            if (it == res.comptime_unrolled_blocks.end()) return false;
            for (const auto& blk : it->second) {
                for (const auto& s : blk->stmts) {
                    if (contains_unscoped_break(s.get(), res)) return true;
                }
            }
            return false;
        } else {
            return false;
        }
    }, stmt->node);
}

bool TypeChecker::block_definitely_diverges(const BlockStmt& blk, const SemaResult& res) const noexcept {
    for (const auto& s : blk.stmts) {
        if (definitely_diverges(s.get(), res)) return true;
    }
    return false;
}

bool TypeChecker::definitely_diverges(const Stmt* stmt, const SemaResult& res) const noexcept {
    if (stmt == nullptr) return false;
    return std::visit([&](const auto& node) -> bool {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ReturnStmt> || std::is_same_v<T, BreakStmt> ||
                      std::is_same_v<T, ContinueStmt>) {
            return true;
        } else if constexpr (std::is_same_v<T, std::unique_ptr<BlockStmt>>) {
            return block_definitely_diverges(*node, res);
        } else if constexpr (std::is_same_v<T, IfStmt>) {
            if (!node.else_stmt) return false;
            return block_definitely_diverges(*node.then_block, res) &&
                   definitely_diverges(node.else_stmt.get(), res);
        } else if constexpr (std::is_same_v<T, ComptimeIfStmt>) {
            auto it = res.comptime_if_taken.find(stmt);
            bool taken = (it != res.comptime_if_taken.end()) && it->second;
            if (taken) {
                return block_definitely_diverges(*node.then_block, res);
            }
            return node.else_stmt && definitely_diverges(node.else_stmt.get(), res);
        } else if constexpr (std::is_same_v<T, ComptimeForStmt>) {
            auto it = res.comptime_unrolled_blocks.find(stmt);
            if (it == res.comptime_unrolled_blocks.end()) return false;
            for (const auto& blk : it->second) {
                if (block_definitely_diverges(*blk, res)) return true;
            }
            return false;
        } else if constexpr (std::is_same_v<T, SwitchStmt>) {
            auto it = res.resolved_switch_cases.find(stmt);
            if (it == res.resolved_switch_cases.end()) return false;
            bool has_default = false;
            for (const SwitchCase* c : it->second.cases) {
                if (c->is_default) has_default = true;
                bool case_div = false;
                for (const auto& bs : c->body) {
                    if (contains_unscoped_break(bs.get(), res)) return false;
                    if (definitely_diverges(bs.get(), res)) case_div = true;
                }
                if (!case_div) return false;
            }
            return has_default || res.exhaustive_switches.contains(stmt);
        } else if constexpr (std::is_same_v<T, ExprStmt>) {
            if (node.expr) {
                if (const auto* call = std::get_if<CallExpr>(&node.expr->node)) {
                    if (auto it = res.calls.find(call); it != res.calls.end()) {
                        return it->second.kind == ResolvedCall::Kind::BuiltinPanic;
                    }
                }
            }
            return false;
        } else {
            return false;
        }
    }, stmt->node);
}

bool TypeChecker::definitely_returns(const Stmt* stmt, const SemaResult& res) const noexcept {
    if (stmt == nullptr) return false;
    return std::visit([&](const auto& node) -> bool {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ReturnStmt>) {
            return true;
        } else if constexpr (std::is_same_v<T, std::unique_ptr<BlockStmt>>) {
            for (const auto& s : node->stmts) {
                if (definitely_returns(s.get(), res)) return true;
            }
            return false;
        } else if constexpr (std::is_same_v<T, IfStmt>) {
            if (!node.else_stmt) return false;
            bool then_ret = false;
            for (const auto& s : node.then_block->stmts) {
                if (definitely_returns(s.get(), res)) {
                    then_ret = true;
                    break;
                }
            }
            return then_ret && definitely_returns(node.else_stmt.get(), res);
        } else if constexpr (std::is_same_v<T, ComptimeIfStmt>) {
            auto it = res.comptime_if_taken.find(stmt);
            bool taken = (it != res.comptime_if_taken.end()) && it->second;
            if (taken) {
                for (const auto& s : node.then_block->stmts) {
                    if (definitely_returns(s.get(), res)) return true;
                }
                return false;
            }
            return node.else_stmt && definitely_returns(node.else_stmt.get(), res);
        } else if constexpr (std::is_same_v<T, ComptimeForStmt>) {
            auto it = res.comptime_unrolled_blocks.find(stmt);
            if (it == res.comptime_unrolled_blocks.end()) return false;
            for (const auto& blk : it->second) {
                for (const auto& s : blk->stmts) {
                    if (definitely_returns(s.get(), res)) return true;
                }
            }
            return false;
        } else if constexpr (std::is_same_v<T, SwitchStmt>) {
            auto it = res.resolved_switch_cases.find(stmt);
            if (it == res.resolved_switch_cases.end()) return false;
            bool has_default = false;
            for (const SwitchCase* c : it->second.cases) {
                if (c->is_default) has_default = true;
                bool case_ret = false;
                for (const auto& bs : c->body) {
                    if (contains_unscoped_break(bs.get(), res)) return false;
                    if (definitely_returns(bs.get(), res)) case_ret = true;
                }
                if (!case_ret) return false;
            }
            return has_default || res.exhaustive_switches.contains(stmt);
        } else if constexpr (std::is_same_v<T, ExprStmt>) {
            if (node.expr) {
                if (const auto* call = std::get_if<CallExpr>(&node.expr->node)) {
                    if (auto it = res.calls.find(call); it != res.calls.end()) {
                        return it->second.kind == ResolvedCall::Kind::BuiltinPanic;
                    }
                }
            }
            return false;
        } else {
            return false;
        }
    }, stmt->node);
}

const Type* TypeChecker::check_func_lit(const FuncLitExpr& lit, const Expr* expr, SemaResult& res,
                                         const ClosureHint* hint) {
    std::vector<const Type*> param_types;
    param_types.reserve(lit.params.size());
    for (size_t i = 0; i < lit.params.size(); ++i) {
        const auto& p = lit.params[i];
        const Type* pty = nullptr;
        if (p.type != nullptr) {
            pty = resolve_type_expr(p.type.get(), res);
            if (pty != nullptr && p.is_variadic) {
                pty = res.types.slice_of(pty);
            }
        } else if (hint && hint->has_param_hints && i < hint->param_types.size() && hint->param_types[i] != nullptr) {
            pty = hint->param_types[i];
        } else {
            diag_.report_error(p.span,
                               std::format("cannot infer type for closure parameter '{}' (add an explicit type annotation)",
                                           p.name));
        }
        if (pty && pty->is_void()) {
            diag_.report_error(p.span, "parameter cannot have type 'void'");
        } else if (pty && pty->is_tuple()) {
            diag_.report_error(p.span, "parameter cannot have tuple type");
        }
        param_types.push_back(pty);
    }

    const Type* explicit_ret = lit.return_type ? resolve_type_expr(lit.return_type.get(), res) : nullptr;
    const Type* expected_ret = lit.return_type ? explicit_ret
                                               : ((hint && hint->has_return_hint) ? hint->return_type : nullptr);
    if (attr_spec_ != nullptr && func_frames_.size() == attr_frame_depth_) {
        if (lit.return_type && explicit_ret == nullptr) return nullptr;
        return declare_attr_lambda(lit, expr, std::move(param_types), expected_ret, res);
    }

    FuncScopeFrame frame;
    frame.scope_base = scopes_.size();
    frame.closure = &lit;
    if (lit.body_expr != nullptr) {
        frame.return_type = expected_ret ? expected_ret : res.types.void_t();
        frame.infer_return_type = false;
    } else {
        if (expected_ret != nullptr) {
            frame.return_type = expected_ret;
            frame.infer_return_type = false;
        } else {
            frame.return_type = nullptr;
            frame.infer_return_type = true;
            frame.saw_return = false;
        }
    }
    func_frames_.push_back(std::move(frame));

    push_scope();
    for (size_t i = 0; i < lit.params.size(); ++i) {
        if (param_types[i] != nullptr) {
            declare_local(lit.params[i].name, param_types[i], false, &lit.params[i], lit.params[i].span,
                          res, lit.params[i].span, false);
        }
    }

    const Type* ret_ty = res.types.void_t();
    if (lit.body_expr != nullptr) {
        const Type* body_hint = (expected_ret && !expected_ret->is_void()) ? expected_ret : nullptr;
        const Type* body_ty = check_expr(lit.body_expr.get(), res, body_hint);
        if (lit.return_type != nullptr) {
            if (explicit_ret && explicit_ret->is_void()) {
                if (body_ty && !body_ty->is_void()) {
                    diag_.report_error(lit.body_expr->span, "void closure expression body cannot return a value");
                }
                ret_ty = res.types.void_t();
            } else {
                if (body_ty && explicit_ret && !is_assignable(explicit_ret, lit.body_expr.get(), res)) {
                    diag_.report_error(lit.body_expr->span,
                                       std::format("cannot return '{}' from closure returning '{}'",
                                                   body_ty->name, explicit_ret->name));
                }
                ret_ty = explicit_ret ? explicit_ret : res.types.void_t();
            }
        } else {
            if (!body_ty) {
                ret_ty = res.types.void_t();
            } else if (expected_ret && !expected_ret->is_void() &&
                       is_assignable(expected_ret, lit.body_expr.get(), res)) {
                ret_ty = expected_ret;
            } else if (body_ty->is_nil()) {
                diag_.report_error(lit.body_expr->span, "cannot infer return type for closure returning 'nil'");
                ret_ty = res.types.void_t();
            } else {
                ret_ty = body_ty;
            }
        }
    } else if (lit.body != nullptr) {
        for (const auto& s : lit.body->stmts) {
            check_stmt(*s, res);
        }
        ret_ty = func_frames_.back().return_type ? func_frames_.back().return_type : res.types.void_t();
        if (!ret_ty->is_void()) {
            bool returns = false;
            for (const auto& s : lit.body->stmts) {
                if (definitely_returns(s.get(), res)) {
                    returns = true;
                    break;
                }
            }
            if (!returns) {
                diag_.report_error(expr->span, "missing return at end of function literal");
            }
        }
    }
    pop_scope();

    const bool variadic = !lit.params.empty() && lit.params.back().is_variadic;
    const Type* fn_ty = res.types.func_of(param_types, ret_ty, variadic);
    res.closure_types[&lit] = fn_ty;
    record_editor_hover(res, lit.arrow_span, fn_ty);
    res.closure_captures[&lit] = std::move(func_frames_.back().captures);
    func_frames_.pop_back();
    return fn_ty;
}

} // namespace baf_lang
