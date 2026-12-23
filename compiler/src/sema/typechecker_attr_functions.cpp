#include "ast/ast_clone.hpp"
#include "sema/comptime_evaluator.hpp"
#include "sema/typechecker_internal.hpp"

#include <algorithm>
#include <format>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>

namespace baf_lang {

namespace {

// Attributes the compiler acts on, some before any constant is known, so only a literal can write them.
bool is_compiler_attr(const Type* type, const SemaResult& res) {
    const StructInfo& info = *type->struct_info;
    const std::string& owner = res.packages[info.owner_pkg_id].std_package_path;
    return owner == "unsafe" || owner == "hint" || (owner == "source" && info.name == "TrackCaller");
}

bool is_attr_type(const Type* type) {
    return type != nullptr && type->is_user_struct() && type->struct_info->is_attr;
}

// The name an attribute function is called by, as in `valid.text`.
std::string callee_name(const CallExpr& call) {
    if (const auto* id = std::get_if<IdentExpr>(&call.callee->node)) return id->name;
    const auto& field = std::get<FieldExpr>(call.callee->node);
    return std::get<IdentExpr>(field.base->node).name + "." + field.field;
}

// Reports what code cannot do at compile time as far as it shows without running it, so that an
// attribute function which cannot work is reported where it is declared. What the ordinary
// functions it calls do is found only by running them.
class ComptimeCodeChecker {
public:
    ComptimeCodeChecker(DiagnosticEngine& diag, std::string subject, const SemaResult& res)
        : diag_(diag), subject_(std::move(subject)), res_(res) {}

    void visit(const BlockStmt& block) {
        for (const auto& stmt : block.stmts) visit(*stmt);
    }

    void visit(const Expr& expr) {
        // A function by name, or a lambda in an argument, which is checked like any other function.
        if (res_.func_values.contains(&expr) || res_.comptime_expr_values.contains(&expr)) return;
        std::visit([&](const auto& node) { visit_node(expr, node); }, expr.node);
    }

private:
    template <typename T>
    void visit(const std::unique_ptr<T>& child) {
        if (child) visit(*child);
    }

    template <typename T>
    void visit(const std::vector<std::unique_ptr<T>>& children) {
        for (const auto& child : children) visit(child);
    }

    void reject(SourceSpan span, std::string_view action) {
        diag_.report_error(span, std::format("{} runs at compile time and cannot {}", subject_, action));
    }

    template <typename T>
    void visit_node(const Expr&, const T&) {} // literals, and parts of enums

    void visit_node(const Expr& expr, const IdentExpr& node) {
        const auto decl = res_.expr_var_decls.find(&expr);
        // Has no entry in the operand that a constant condition skips, which is not checked.
        if (decl != res_.expr_var_decls.end() && decl->second == nullptr) {
            reject(expr.span, std::format("use package-level variable '{}'", node.name));
        }
    }
    void visit_node(const Expr& expr, const FieldExpr& node) {
        if (const auto global = res_.qualified_globals.find(&node); global != res_.qualified_globals.end()) {
            if (!global->second.is_const) {
                reject(expr.span, std::format("use package-level variable '{}'", global->second.name));
            }
            return;
        }
        if (res_.fields.contains(&node) || res_.bound_methods.contains(&node)) visit(node.base);
    }
    void visit_node(const Expr& expr, const CallExpr& node) {
        const auto call = res_.calls.find(&node);
        if (call != res_.calls.end()) {
            const ResolvedCall& resolved = call->second;
            using Kind = ResolvedCall::Kind;
            if (!sema_detail::is_comptime_call(resolved)) {
                reject(expr.span, std::format("call '{}'", sema_detail::called_name(node)));
                return;
            }
            const Expr* callee = node.callee.get();
            if (resolved.kind == Kind::ClosureCall) {
                visit(*callee);
            } else if (resolved.kind == Kind::Method || resolved.kind == Kind::InterfaceCall ||
                       resolved.kind == Kind::BuiltinEnumName) {
                if (const auto* generic = std::get_if<GenericInstExpr>(&callee->node)) callee = generic->target.get();
                visit(std::get<FieldExpr>(callee->node).base);
            }
        }
        visit(node.args);
    }
    void visit_node(const Expr&, const UnaryExpr& node) { visit(node.operand); }
    void visit_node(const Expr&, const BinaryExpr& node) {
        visit(node.lhs);
        visit(node.rhs);
    }
    void visit_node(const Expr&, const StructLitExpr& node) {
        for (const auto& field : node.fields) visit(field.value);
    }
    void visit_node(const Expr&, const SliceLitExpr& node) { visit(node.elems); }
    void visit_node(const Expr&, const ArrayLitExpr& node) { visit(node.elems); }
    void visit_node(const Expr&, const SliceConvExpr& node) { visit(node.arg); }
    void visit_node(const Expr&, const MapLitExpr& node) {
        for (const auto& entry : node.entries) {
            visit(entry.key);
            visit(entry.val);
        }
    }
    void visit_node(const Expr&, const MakeExpr& node) { visit(node.args); }
    void visit_node(const Expr&, const IndexExpr& node) {
        visit(node.base);
        visit(node.index);
    }
    void visit_node(const Expr&, const SliceExpr& node) {
        visit(node.base);
        visit(node.low);
        visit(node.high);
    }
    void visit_node(const Expr&, const FuncLitExpr& node) {
        visit(node.body);
        visit(node.body_expr);
    }
    void visit_node(const Expr&, const GenericInstExpr& node) { visit(node.target); }
    void visit_node(const Expr&, const TryExpr& node) { visit(node.operand); }
    void visit_node(const Expr&, const CatchExpr& node) {
        visit(node.lhs);
        visit(node.handler);
    }
    void visit_node(const Expr&, const OrExpr& node) {
        visit(node.lhs);
        visit(node.fallback_expr);
        visit(node.fallback_block);
    }

    void visit(const Stmt& stmt) {
        std::visit([&](const auto& node) { visit_node(stmt, node); }, stmt.node);
    }

    void visit_node(const Stmt&, const std::unique_ptr<BlockStmt>& node) { visit(node); }
    void visit_node(const Stmt&, const VarStmt& node) { visit(node.init); }
    void visit_node(const Stmt&, const ConstStmt& node) { visit(node.init); }
    void visit_node(const Stmt&, const ShortVarStmt& node) { visit(node.init); }
    void visit_node(const Stmt&, const CommaOkStmt& node) {
        visit(node.map_expr);
        visit(node.key_expr);
    }
    void visit_node(const Stmt&, const MultiAssignStmt& node) {
        visit(node.values);
        visit(node.targets);
    }
    void visit_node(const Stmt&, const AssignStmt& node) {
        visit(node.value);
        visit(node.target);
    }
    void visit_node(const Stmt&, const IncDecStmt& node) { visit(node.target); }
    void visit_node(const Stmt&, const IfStmt& node) {
        visit(node.init);
        visit(node.cond);
        visit(node.then_block);
        visit(node.else_stmt);
    }
    void visit_node(const Stmt&, const ForStmt& node) {
        visit(node.init);
        visit(node.cond);
        visit(node.post);
        visit(node.body);
    }
    void visit_node(const Stmt&, const ForRangeStmt& node) {
        visit(node.iterable);
        visit(node.body);
    }
    void visit_node(const Stmt& stmt, const SwitchStmt& node) {
        visit(node.init);
        visit(node.tag);
        const auto resolved = res_.resolved_switch_cases.find(&stmt);
        if (resolved == res_.resolved_switch_cases.end()) return;
        for (const SwitchCase* sc : resolved->second.cases) {
            visit(sc->exprs);
            visit(sc->body);
        }
    }
    void visit_node(const Stmt&, const DeferStmt& node) { visit(node.call); }
    void visit_node(const Stmt&, const ReturnStmt& node) { visit(node.values); }
    void visit_node(const Stmt&, const BreakStmt&) {}
    void visit_node(const Stmt&, const ContinueStmt&) {}
    void visit_node(const Stmt& stmt, const ComptimeIfStmt& node) {
        const auto taken = res_.comptime_if_taken.find(&stmt);
        if (taken == res_.comptime_if_taken.end()) return;
        if (taken->second) {
            visit(node.then_block);
        } else {
            visit(node.else_stmt);
        }
    }
    void visit_node(const Stmt& stmt, const ComptimeForStmt&) {
        const auto blocks = res_.comptime_unrolled_blocks.find(&stmt);
        if (blocks != res_.comptime_unrolled_blocks.end()) visit(blocks->second);
    }
    void visit_node(const Stmt&, const ExprStmt& node) { visit(node.expr); }

    DiagnosticEngine& diag_;
    std::string subject_;
    const SemaResult& res_;
};

// Where an evaluation failed: the innermost calls, and the outermost one of a deep chain.
std::string describe_frames(const std::vector<sema_detail::ComptimeFrame>& frames, const SemaResult& res) {
    constexpr size_t kInnermost = 4;
    std::string out;
    for (size_t i = 0; i < frames.size(); ++i) {
        const auto& [func, span] = frames[i];
        if (func == nullptr) continue;
        if (i >= kInnermost && i + 1 < frames.size()) {
            if (i == kInnermost) out += ", ...";
            continue;
        }
        std::string_view file = res.func_sigs.at(func).source_file;
        file.remove_prefix(file.rfind('/') + 1); // npos + 1 is 0
        out += std::format("{}in '{}' at {}:{}", out.empty() ? " (" : ", called ", func->name, file, span.start.line);
    }
    return out.empty() ? out : out + ")";
}

} // namespace

size_t TypeChecker::error_count() const noexcept {
    return static_cast<size_t>(std::ranges::count(diag_.diagnostics(), DiagnosticLevel::Error, &Diagnostic::level));
}

void TypeChecker::check_attr_funcs(const File& file, SemaResult& res) {
    for (const auto& decl : file.decls) {
        const auto* fn = std::get_if<FuncDecl>(&decl.node);
        // Generic functions have no signature until they are instantiated.
        if (fn != nullptr && fn->is_attr && res.func_sigs.contains(fn)) check_attr_func(*fn, res);
    }
}

void TypeChecker::check_attr_func(const FuncDecl& fn, SemaResult& res) {
    const size_t errors = error_count();
    // Not callable until checked, or if a type in its signature is already in error.
    attr_funcs_[&fn] = false;
    const FuncSig& sig = res.func_sigs.at(&fn);
    if (sig.return_type != nullptr && !is_attr_type(sig.return_type)) {
        diag_.report_error(fn.return_type->span,
                           std::format("'attr' function '{}' must return an 'attr' struct, not '{}'",
                                       fn.name, sig.return_type->name));
    } else if (sig.return_type != nullptr && is_compiler_attr(sig.return_type, res)) {
        diag_.report_error(fn.return_type->span,
                           std::format("'attr' function '{}' cannot return '{}', which the compiler reads and "
                                       "must be written as '@{}{{...}}'",
                                       fn.name, sig.return_type->name, sig.return_type->name));
    }
    check_function(fn, res);
    if (error_count() != errors) return;
    ComptimeCodeChecker(diag_, std::format("'attr' function '{}'", fn.name), res).visit(*fn.body);
    attr_funcs_[&fn] = error_count() == errors && sig.return_type != nullptr &&
                       !std::ranges::contains(sig.params, nullptr);
}

void TypeChecker::check_apart(size_t pkg_id, std::string_view file,
                              const std::unordered_map<std::string, size_t>* file_imports,
                              std::unordered_map<std::string, const Type*> bindings, SemaResult& res,
                              const std::function<void()>& check) {
    PackageScopeGuard scope_guard(*this, pkg_id, res);
    DiagnosticEngine::FileScope file_scope(diag_, file);
    sema_detail::ContextGuard guard(current_pkg_id_, pkg_id, current_file_imports_, file_imports, type_param_scopes_);
    auto outer_types = std::exchange(type_param_scopes_, {std::move(bindings)});
    auto outer_frames = std::exchange(func_frames_, {});
    auto outer_large_locals = std::exchange(large_locals_, {});
    TypeSwitchState* const outer_switch = std::exchange(type_switch_, nullptr);
    const Expr* const outer_suppress = std::exchange(suppress_use_ident_, nullptr);
    const AttrSpec* const outer_spec = std::exchange(attr_spec_, nullptr);
    check();
    attr_spec_ = outer_spec;
    suppress_use_ident_ = outer_suppress;
    type_switch_ = outer_switch;
    large_locals_ = std::move(outer_large_locals);
    func_frames_ = std::move(outer_frames);
    type_param_scopes_ = std::move(outer_types);
}

std::optional<std::string> TypeChecker::prepare_for_comptime(const FuncDecl& fn, SemaResult& res) {
    if (!func_states_.contains(&fn)) {
        const auto check = [&] { check_function(fn, res); };
        const auto item = std::ranges::find(mono_worklist_, &fn, &MonoWorkItem::decl);
        FuncSig& sig = res.func_sigs.at(&fn);
        if (item != mono_worklist_.end()) {
            check_apart(item->pkg_id, item->file, item->file_imports, item->type_bindings, res, check);
        } else {
            // The function's own attributes may not be known yet, but its body can depend on this one.
            const auto& imports = res.packages[sig.pkg_id].decl_file_imports;
            const auto it = imports.find(&fn);
            sig.track_caller = sig.track_caller || std::ranges::any_of(fn.attrs, [](const AttrSpec& spec) {
                const auto* lit = std::get_if<StructLitExpr>(&spec.value->node);
                return lit != nullptr && lit->type_name == "TrackCaller";
            });
            check_apart(sig.pkg_id, declaration_file(&fn), it != imports.end() ? it->second : nullptr, {}, res, check);
        }
    }
    switch (func_states_.at(&fn)) {
    case FuncState::Checking:
        return std::format("it calls '{}', whose own code needs this attribute", fn.name);
    case FuncState::Failed: return "";
    case FuncState::Checked: break;
    }
    return std::nullopt;
}

bool TypeChecker::can_read_attrs(const Type* type, SourceSpan span, std::string_view name) {
    if (!attrs_incomplete_pkg_ || func_frames_.empty() || !(type->is_struct() || type->is_enum())) return true;
    // Those of a generic instance can depend on the package that made it.
    if (type->type_owner_pkg_id() != *attrs_incomplete_pkg_ && type->type_generic_args().empty()) return true;
    // A loop over fields checks its body once for each.
    if (current_func_ != nullptr && std::exchange(attrs_error_func_, current_func_) == current_func_) return false;
    diag_.report_error(span, std::format("'{}' runs at compile time for an attribute and cannot use '{}', because the "
                                         "attributes of '{}' are not known yet",
                                         current_func_ != nullptr ? current_func_->name : "it", name, type->name));
    return false;
}

const Type* TypeChecker::check_attr_call(const Expr& expr, const Type* annotated, SemaResult& res) {
    const auto& call = std::get<CallExpr>(expr.node);
    const std::string name = callee_name(call);
    const size_t errors = error_count();

    size_t pkg_id = current_pkg_id_;
    const auto* id = std::get_if<IdentExpr>(&call.callee->node);
    const auto* field = std::get_if<FieldExpr>(&call.callee->node);
    if (field != nullptr) {
        const std::string& alias = std::get<IdentExpr>(field->base->node).name;
        const auto dep_id = lookup_import(alias);
        if (!dep_id) {
            diag_.report_error(field->base->span, std::format("undefined package '{}'", alias));
            return nullptr;
        }
        pkg_id = *dep_id;
    }
    const std::string& func_name = id != nullptr ? id->name : field->field;
    const PackageSema& pkg = res.packages[pkg_id];
    if (pkg.named_structs.contains(func_name)) {
        diag_.report_error(expr.span, std::format("'{}' is a type; write '@{}{{...}}'", name, name));
        return nullptr;
    }

    const auto not_attr_function = [&] {
        diag_.report_error(expr.span, std::format("'{}' is not an 'attr' function (declare with 'attr fn')", name));
        return nullptr;
    };
    const FuncDecl* func = nullptr;
    const Type* type = nullptr;
    if (const auto git = pkg.generic_funcs.find(func_name); git != pkg.generic_funcs.end()) {
        const FuncDecl* tmpl = git->second;
        if (!tmpl->is_attr) return not_attr_function();
        if (!tmpl->is_public && pkg_id != current_pkg_id_) {
            diag_.report_error(expr.span, std::format("cannot call private function '{}'", name));
            return nullptr;
        }
        if (annotated == nullptr) {
            diag_.report_error(expr.span, std::format("attribute '@{}' only applies to types and fields", name));
            return nullptr;
        }
        const std::vector<const Type*> type_args{annotated};
        const auto it = pkg.decl_file_imports.find(tmpl);
        const auto* imports = it != pkg.decl_file_imports.end() ? it->second : nullptr;
        if (!check_type_param_constraints(pkg_id, tmpl, tmpl->type_params, type_args, expr.span, res)) return nullptr;
        func = instantiate_generic_func(tmpl, pkg_id, imports,
                                        {{tmpl->type_params[0].name, annotated}}, type_args, "", expr.span, res);
        const FuncSig& sig = res.func_sigs.at(func);
        sema_detail::unpack_variadic_args(call);
        check_call_args(sig.params, sig.is_variadic, call, &expr, name, res);
        type = sig.return_type;
        res.calls[&call] = ResolvedCall{ResolvedCall::Kind::DirectFunc, func, false, false, nullptr};
        res.expr_types[&expr] = type;
    } else {
        type = check_expr(&expr, res);
        if (error_count() != errors) return nullptr;
        const auto resolved = res.calls.find(&call);
        if (resolved == res.calls.end() || resolved->second.kind != ResolvedCall::Kind::DirectFunc ||
            !resolved->second.func->is_attr) {
            return not_attr_function();
        }
        func = resolved->second.func;
    }
    if (error_count() != errors) return nullptr;

    const auto state = attr_funcs_.find(func);
    if (state == attr_funcs_.end()) {
        diag_.report_error(expr.span, std::format("'@{}' is needed by a package-level initializer, which is "
                                                  "evaluated before the package's 'attr' functions", name));
        return nullptr;
    }
    if (!state->second) return nullptr; // already reported
    ComptimeCodeChecker args(diag_, std::format("argument of '@{}'", name), res);
    for (const auto& arg : call.args) args.visit(*arg);
    return error_count() == errors ? type : nullptr;
}

const Type* TypeChecker::declare_attr_lambda(const FuncLitExpr& lit, const Expr* expr,
                                             std::vector<const Type*> params, const Type* return_type,
                                             SemaResult& res) {
    if (std::ranges::contains(params, nullptr)) return nullptr;
    if (return_type == nullptr) {
        diag_.report_error(expr->span, "cannot infer the return type of a function in an attribute "
                                       "(add an explicit return type)");
        return nullptr;
    }
    std::string name = "@";
    if (const auto* call = std::get_if<CallExpr>(&attr_spec_->value->node)) {
        name += callee_name(*call);
    } else {
        const auto& attr = std::get<StructLitExpr>(attr_spec_->value->node);
        name += attr.pkg_alias.empty() ? attr.type_name : attr.pkg_alias + "." + attr.type_name;
    }

    auto fn = std::make_unique<FuncDecl>();
    fn->span = expr->span;
    fn->name = std::move(name);
    for (const Param& p : lit.params) fn->params.push_back(clone_param(p));
    if (lit.body) {
        fn->body = clone_block(lit.body.get());
    } else {
        fn->body = std::make_unique<BlockStmt>();
        fn->body->span = lit.body_expr->span;
        auto stmt = std::make_unique<Stmt>();
        stmt->span = lit.body_expr->span;
        if (return_type->is_void()) {
            stmt->node = ExprStmt{clone_expr(lit.body_expr.get())};
        } else {
            ReturnStmt ret;
            ret.values.push_back(clone_expr(lit.body_expr.get()));
            stmt->node = std::move(ret);
        }
        fn->body->stmts.push_back(std::move(stmt));
    }

    const FuncDecl* decl = fn.get();
    FuncSig sig;
    sig.pkg_id = current_pkg_id_;
    sig.decl = decl;
    sig.name = decl->name;
    sig.is_variadic = !lit.params.empty() && lit.params.back().is_variadic;
    sig.params = std::move(params);
    sig.return_type = return_type;
    const Type* type = res.types.func_of(sig.params, return_type, sig.is_variadic);
    res.mono_mangled_names.emplace(decl, std::format("baf_attr_p{}_{}", current_pkg_id_, mono_counter_++));
    res.func_sigs.emplace(decl, std::move(sig));
    res.mono_funcs.push_back(MonoFuncEntry{current_pkg_id_, std::move(fn)});
    res.func_values[expr] = decl;
    record_editor_hover(res, lit.arrow_span, type);

    std::unordered_map<std::string, const Type*> bindings;
    for (const auto& scope : type_param_scopes_) {
        for (const auto& [param, arg] : scope) bindings.insert_or_assign(param, arg);
    }
    mono_worklist_.push_back(MonoWorkItem{decl, current_pkg_id_, current_file_imports_, std::move(bindings),
                                          diag_.file()});
    return type;
}

std::optional<ConstVal> TypeChecker::eval_attr_call(const Expr& expr, const Type* annotated, SemaResult& res) {
    auto result = sema_detail::evaluate_at_comptime(
        expr, res, [&](const FuncDecl& fn) { return prepare_for_comptime(fn, res); });
    if (result.value) return std::move(result.value);

    const auto& call = std::get<CallExpr>(expr.node);
    const std::string name = callee_name(call);
    // A panic in an attribute function is its message to whoever wrote the attribute.
    const bool is_message = result.panicked && (result.frames.empty() || result.frames[0].func == nullptr ||
                                                result.frames[0].func->is_attr);
    if (is_message) {
        const FuncSig& sig = res.func_sigs.at(res.calls.at(&call).func);
        const std::string target =
            sig.type_args.empty() || annotated == nullptr ? "" : std::format(" on type '{}'", annotated->name);
        diag_.report_error(expr.span, std::format("'@{}'{}: {}", name, target, result.error));
    } else if (!result.error.empty()) {
        diag_.report_error(expr.span, std::format("cannot evaluate '@{}': {}{}{}", name,
                                                  result.panicked ? "panic: " : "", result.error,
                                                  describe_frames(result.frames, res)));
    } else if (!diag_.has_errors()) {
        diag_.report_error(expr.span, std::format("cannot evaluate '@{}' at compile time", name));
    }
    return std::nullopt;
}

} // namespace baf_lang
