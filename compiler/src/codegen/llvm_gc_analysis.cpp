#include "codegen/llvm_codegen_internal.hpp"

#include <algorithm>
#include <type_traits>

namespace baf_lang::codegen_detail {

void CodegenImpl::scan_expr_may_gc(const Expr* e, bool& direct_gc, std::vector<const FuncDecl*>& fn_callees) {
    if (!e) return;
    if (sema_.any_tuple_coercions.contains(e)) {
        direct_gc = true;
    }
    if (sema_.iface_coercions.contains(e)) {
        if (auto it = sema_.expr_types.find(e); it != sema_.expr_types.end() && it->second && !it->second->is_pointer()) {
            direct_gc = true;
        }
    }
    if (sema_.comptime_expr_values.contains(e)) {
        return;
    }
    if (sema_.comptime_field_access.contains(e)) {
        const auto& call = std::get<CallExpr>(e->node);
        scan_expr_may_gc(call.args[0].get(), direct_gc, fn_callees);
        return;
    }
    std::visit([&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, UnaryExpr>) {
            if (is_struct_lit_addr(node)) direct_gc = true;
            scan_expr_may_gc(node.operand.get(), direct_gc, fn_callees);
        } else if constexpr (std::is_same_v<T, BinaryExpr>) {
            scan_expr_may_gc(node.lhs.get(), direct_gc, fn_callees);
            scan_expr_may_gc(node.rhs.get(), direct_gc, fn_callees);
            if (node.op == TokenKind::Plus) {
                if (auto it = sema_.expr_types.find(e); it != sema_.expr_types.end() && it->second && it->second->is_string()) {
                    direct_gc = true;
                }
            }
        } else if constexpr (std::is_same_v<T, FieldExpr>) {
            scan_expr_may_gc(node.base.get(), direct_gc, fn_callees);
            if (sema_.bound_methods.contains(&node)) {
                direct_gc = true;
            }
        } else if constexpr (std::is_same_v<T, GenericInstExpr>) {
            scan_expr_may_gc(node.target.get(), direct_gc, fn_callees);
        } else if constexpr (std::is_same_v<T, TryExpr>) {
            scan_expr_may_gc(node.operand.get(), direct_gc, fn_callees);
        } else if constexpr (std::is_same_v<T, CatchExpr>) {
            scan_expr_may_gc(node.lhs.get(), direct_gc, fn_callees);
            if (sema_.escaped_vars.contains(e)) {
                direct_gc = true;
            }
            for (const auto& sub : node.handler->stmts) {
                scan_stmt_may_gc(sub.get(), direct_gc, fn_callees);
            }
        } else if constexpr (std::is_same_v<T, OrExpr>) {
            scan_expr_may_gc(node.lhs.get(), direct_gc, fn_callees);
            if (node.fallback_expr) {
                scan_expr_may_gc(node.fallback_expr.get(), direct_gc, fn_callees);
            }
            if (node.fallback_block) {
                for (const auto& sub : node.fallback_block->stmts) {
                    scan_stmt_may_gc(sub.get(), direct_gc, fn_callees);
                }
            }
        } else if constexpr (std::is_same_v<T, FuncLitExpr>) {
            if (auto cit = sema_.closure_captures.find(&node);
                cit != sema_.closure_captures.end() && !cit->second.empty()) {
                direct_gc = true;
            }
        } else if constexpr (std::is_same_v<T, StructLitExpr>) {
            for (const auto& fld : node.fields) {
                scan_expr_may_gc(fld.value.get(), direct_gc, fn_callees);
            }
        } else if constexpr (std::is_same_v<T, SliceLitExpr>) {
            direct_gc = true;
            for (const auto& el : node.elems) {
                scan_expr_may_gc(el.get(), direct_gc, fn_callees);
            }
        } else if constexpr (std::is_same_v<T, ArrayLitExpr>) {
            for (const auto& el : node.elems) {
                scan_expr_may_gc(el.get(), direct_gc, fn_callees);
            }
        } else if constexpr (std::is_same_v<T, SliceConvExpr>) {
            direct_gc = true;
            scan_expr_may_gc(node.arg.get(), direct_gc, fn_callees);
        } else if constexpr (std::is_same_v<T, MapLitExpr>) {
            direct_gc = true;
            for (const auto& en : node.entries) {
                scan_expr_may_gc(en.key.get(), direct_gc, fn_callees);
                scan_expr_may_gc(en.val.get(), direct_gc, fn_callees);
            }
        } else if constexpr (std::is_same_v<T, NewExpr>) {
            direct_gc = true;
        } else if constexpr (std::is_same_v<T, MakeExpr>) {
            direct_gc = true;
            for (const auto& a : node.args) {
                scan_expr_may_gc(a.get(), direct_gc, fn_callees);
            }
        } else if constexpr (std::is_same_v<T, IndexExpr>) {
            scan_expr_may_gc(node.base.get(), direct_gc, fn_callees);
            scan_expr_may_gc(node.index.get(), direct_gc, fn_callees);
        } else if constexpr (std::is_same_v<T, SliceExpr>) {
            scan_expr_may_gc(node.base.get(), direct_gc, fn_callees);
            if (node.low) scan_expr_may_gc(node.low.get(), direct_gc, fn_callees);
            if (node.high) scan_expr_may_gc(node.high.get(), direct_gc, fn_callees);
        } else if constexpr (std::is_same_v<T, CallExpr>) {
            scan_expr_may_gc(node.callee.get(), direct_gc, fn_callees);
            for (const auto& arg : node.args) {
                scan_expr_may_gc(arg.get(), direct_gc, fn_callees);
            }
            const ResolvedCall& rc = sema_.calls.at(&node);
            if (rc.kind == ResolvedCall::Kind::BuiltinAppend ||
                rc.kind == ResolvedCall::Kind::BuiltinGrow ||
                rc.kind == ResolvedCall::Kind::BuiltinShrink ||
                rc.kind == ResolvedCall::Kind::BuiltinFmtSprintf ||
                rc.kind == ResolvedCall::Kind::ClosureCall ||
                rc.kind == ResolvedCall::Kind::InterfaceCall ||
                rc.kind == ResolvedCall::Kind::IntrinsicTaskStart ||
                (rc.kind == ResolvedCall::Kind::BuiltinPanic && !node.args.empty() &&
                 (sema_.iface_coercions.contains(node.args[0].get()) ||
                  (sema_.expr_types.contains(node.args[0].get()) &&
                   sema_.expr_types.at(node.args[0].get())->is_interface()))) ||
                (sema_.uses_spawn &&
                 (rc.kind == ResolvedCall::Kind::BuiltinFmtPrintf ||
                  rc.kind == ResolvedCall::Kind::IntrinsicSyscall1 ||
                  rc.kind == ResolvedCall::Kind::IntrinsicSyscall3 ||
                  rc.kind == ResolvedCall::Kind::IntrinsicSyscall6)) ||
                (rc.kind == ResolvedCall::Kind::Conversion && rc.conversion_target &&
                 rc.conversion_target->is_string())) {
                direct_gc = true;
            } else if (rc.kind == ResolvedCall::Kind::DirectFunc ||
                       rc.kind == ResolvedCall::Kind::Method) {
                if (rc.func == nullptr || rc.func->is_intrinsic ||
                    (rc.func->is_extern && !rc.func->is_runtime)) {
                    direct_gc = true;
                } else if (!rc.func->is_extern) {
                    fn_callees.push_back(rc.func);
                }
            }
        }
    }, e->node);
}

// Reports whether evaluating e could do more than read memory: call a function or allocate.
bool CodegenImpl::expr_may_have_effects(const Expr* e) const {
    if (e == nullptr || sema_.comptime_expr_values.contains(e)) return false;
    return std::visit([&](const auto& node) -> bool {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, IdentExpr> || std::is_same_v<T, IntLitExpr> ||
                      std::is_same_v<T, FloatLitExpr> || std::is_same_v<T, BoolLitExpr> ||
                      std::is_same_v<T, StringLitExpr> || std::is_same_v<T, NilExpr>) {
            return false;
        } else if constexpr (std::is_same_v<T, FieldExpr>) {
            return sema_.bound_methods.contains(&node) || expr_may_have_effects(node.base.get());
        } else if constexpr (std::is_same_v<T, IndexExpr>) {
            const Type* base = sema_.expr_types.at(node.base.get());
            return base->is_map() || expr_may_have_effects(node.base.get()) || expr_may_have_effects(node.index.get());
        } else if constexpr (std::is_same_v<T, UnaryExpr>) {
            return expr_may_have_effects(node.operand.get());
        } else {
            return true;
        }
    }, e->node);
}

// Storing an element can grow the map, which allocates.
bool CodegenImpl::is_map_element(const Expr& target) const {
    const auto* index = std::get_if<IndexExpr>(&target.node);
    return index != nullptr && sema_.expr_types.at(index->base.get())->is_map();
}

void CodegenImpl::scan_stmt_may_gc(const Stmt* s, bool& direct_gc, std::vector<const FuncDecl*>& fn_callees) {
    if (!s) return;
    auto scan_expr = [&](auto& /*self*/, const Expr* e) -> void {
        scan_expr_may_gc(e, direct_gc, fn_callees);
    };

    std::visit([&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, std::unique_ptr<BlockStmt>>) {
            for (const auto& sub : node->stmts) scan_stmt_may_gc(sub.get(), direct_gc, fn_callees);
        } else if constexpr (std::is_same_v<T, VarStmt>) {
            if (sema_.escaped_vars.contains(s)) direct_gc = true;
            if (node.init) scan_expr(scan_expr, node.init.get());
        } else if constexpr (std::is_same_v<T, ConstStmt>) {
            if (sema_.escaped_vars.contains(s)) direct_gc = true;
            if (node.init) scan_expr(scan_expr, node.init.get());
        } else if constexpr (std::is_same_v<T, ShortVarStmt>) {
            if (sema_.escaped_vars.contains(s)) direct_gc = true;
            scan_expr(scan_expr, node.init.get());
        } else if constexpr (std::is_same_v<T, CommaOkStmt>) {
            scan_expr(scan_expr, node.map_expr.get());
            scan_expr(scan_expr, node.key_expr.get());
            if (node.is_short_decl && (sema_.escaped_vars.contains(s) || sema_.escaped_vars.contains(&node.ok_name))) {
                direct_gc = true;
            }
        } else if constexpr (std::is_same_v<T, MultiAssignStmt>) {
            for (const auto& tg : node.targets) {
                if (sema_.escaped_vars.contains(tg.get()) || is_map_element(*tg)) direct_gc = true;
                scan_expr(scan_expr, tg.get());
            }
            for (const auto& v : node.values) {
                scan_expr(scan_expr, v.get());
            }
            if (node.values.size() == 1) {
                if (auto vit = sema_.expr_types.find(node.values[0].get());
                    vit != sema_.expr_types.end() && vit->second && vit->second->is_tuple()) {
                    for (size_t i = 0; i < node.targets.size(); ++i) {
                        if (auto tit = sema_.expr_types.find(node.targets[i].get());
                            tit != sema_.expr_types.end() && tit->second &&
                            tit->second->is_interface() &&
                            !vit->second->tuple_elems[i]->is_pointer() &&
                            tit->second != vit->second->tuple_elems[i]) {
                            direct_gc = true;
                        }
                    }
                }
            }
        } else if constexpr (std::is_same_v<T, AssignStmt>) {
            if (is_map_element(*node.target)) direct_gc = true;
            scan_expr(scan_expr, node.target.get());
            scan_expr(scan_expr, node.value.get());
            if (node.op == TokenKind::PlusAssign) {
                if (auto it = sema_.expr_types.find(node.target.get());
                    it != sema_.expr_types.end() && it->second && it->second->is_string()) {
                    direct_gc = true;
                }
            }
        } else if constexpr (std::is_same_v<T, IncDecStmt>) {
            if (is_map_element(*node.target)) direct_gc = true;
            scan_expr(scan_expr, node.target.get());
        } else if constexpr (std::is_same_v<T, IfStmt>) {
            if (node.init) scan_stmt_may_gc(node.init.get(), direct_gc, fn_callees);
            scan_expr(scan_expr, node.cond.get());
            for (const auto& sub : node.then_block->stmts) scan_stmt_may_gc(sub.get(), direct_gc, fn_callees);
            if (node.else_stmt) scan_stmt_may_gc(node.else_stmt.get(), direct_gc, fn_callees);
        } else if constexpr (std::is_same_v<T, ForStmt>) {
            direct_gc |= sema_.uses_spawn;
            if (node.init) scan_stmt_may_gc(node.init.get(), direct_gc, fn_callees);
            if (node.cond) scan_expr(scan_expr, node.cond.get());
            if (node.post) scan_stmt_may_gc(node.post.get(), direct_gc, fn_callees);
            for (const auto& sub : node.body->stmts) scan_stmt_may_gc(sub.get(), direct_gc, fn_callees);
        } else if constexpr (std::is_same_v<T, ForRangeStmt>) {
            direct_gc |= sema_.uses_spawn;
            scan_expr(scan_expr, node.iterable.get());
            if (sema_.push_iters.contains(s)) {
                direct_gc = true;
            }
            if (sema_.escaped_vars.contains(s) ||
                sema_.escaped_vars.contains(&node.val_name)) {
                direct_gc = true;
            }
            for (const auto& sub : node.body->stmts) scan_stmt_may_gc(sub.get(), direct_gc, fn_callees);
        } else if constexpr (std::is_same_v<T, SwitchStmt>) {
            if (node.init) scan_stmt_may_gc(node.init.get(), direct_gc, fn_callees);
            if (node.tag) scan_expr(scan_expr, node.tag.get());
            for (const SwitchCase* c : sema_.resolved_switch_cases.at(s).cases) {
                for (const auto& ce : c->exprs) scan_expr(scan_expr, ce.get());
                for (const auto& bs : c->body) scan_stmt_may_gc(bs.get(), direct_gc, fn_callees);
            }
        } else if constexpr (std::is_same_v<T, DeferStmt>) {
            direct_gc = true;
            scan_expr(scan_expr, node.call.get());
        } else if constexpr (std::is_same_v<T, ReturnStmt>) {
            for (const auto& v : node.values) scan_expr(scan_expr, v.get());
        } else if constexpr (std::is_same_v<T, ComptimeIfStmt>) {
            if (sema_.comptime_if_taken.at(s)) {
                for (const auto& sub : node.then_block->stmts) {
                    scan_stmt_may_gc(sub.get(), direct_gc, fn_callees);
                }
            } else if (node.else_stmt) {
                scan_stmt_may_gc(node.else_stmt.get(), direct_gc, fn_callees);
            }
        } else if constexpr (std::is_same_v<T, ComptimeForStmt>) {
            for (const auto& blk : sema_.comptime_unrolled_blocks.at(s)) {
                for (const auto& sub : blk->stmts) {
                    scan_stmt_may_gc(sub.get(), direct_gc, fn_callees);
                }
            }
        } else if constexpr (std::is_same_v<T, ExprStmt>) {
            scan_expr(scan_expr, node.expr.get());
        }
    }, s->node);
}

bool CodegenImpl::block_may_gc(const BlockStmt& blk) {
    bool direct_gc = false;
    std::vector<const FuncDecl*> deps;
    for (const auto& s : blk.stmts) {
        scan_stmt_may_gc(s.get(), direct_gc, deps);
        if (direct_gc) return true;
    }
    for (const FuncDecl* d : deps) {
        if (may_gc_funcs_.contains(d)) return true;
    }
    return false;
}

bool CodegenImpl::expr_may_gc(const Expr& e) {
    bool direct_gc = false;
    std::vector<const FuncDecl*> deps;
    scan_expr_may_gc(&e, direct_gc, deps);
    if (direct_gc) return true;
    for (const FuncDecl* d : deps) {
        if (may_gc_funcs_.contains(d)) return true;
    }
    return false;
}

void CodegenImpl::compute_may_gc_funcs() {
    may_gc_funcs_.clear();
    std::unordered_map<const FuncDecl*, std::vector<const FuncDecl*>> callees;

    auto analyze_fn = [&](const FuncDecl* fn) {
        // The type checker has verified that runtime-mode functions cannot collect.
        if (!fn || fn->is_extern || fn->is_intrinsic || fn->is_runtime || !fn->body || !sema_.func_sigs.contains(fn)) {
            return;
        }
        bool direct_gc = false;
        if (fn->receiver.has_value() && sema_.escaped_vars.contains(&fn->receiver.value())) {
            direct_gc = true;
        }
        for (const auto& p : fn->params) {
            if (sema_.escaped_vars.contains(&p)) {
                direct_gc = true;
            }
        }
        auto& fn_callees = callees[fn];
        for (const auto& s : fn->body->stmts) {
            scan_stmt_may_gc(s.get(), direct_gc, fn_callees);
        }
        if (direct_gc) {
            may_gc_funcs_.insert(fn);
        }
    };

    for (const PackageView& pkg : packages_) {
        for (const File* f : pkg.files) {
            for (const auto& decl : f->decls) {
                if (const auto* fn = std::get_if<FuncDecl>(&decl.node)) {
                    analyze_fn(fn);
                }
            }
        }
    }
    for (const auto& mf : sema_.mono_funcs) {
        analyze_fn(mf.decl.get());
    }

    bool changed = true;
    while (changed) {
        changed = false;
        for (const auto& [fn, deps] : callees) {
            if (may_gc_funcs_.contains(fn)) continue;
            for (const FuncDecl* callee : deps) {
                if (may_gc_funcs_.contains(callee)) {
                    may_gc_funcs_.insert(fn);
                    changed = true;
                    break;
                }
            }
        }
    }
}

// Shadow-stack pre-scan reserves root slots before emitting the function body.
uint64_t CodegenImpl::count_var_roots(const void* decl_node, const Type* ty) {
    if (decl_node != nullptr && sema_.escaped_vars.contains(decl_node)) {
        return 1; // Escaped local is boxed into a single heap pointer in gc.frame.roots
    }
    return count_gc_ptrs_in_type(ty);
}

void CodegenImpl::add_temp_root_range(FuncCtx& fctx, const Expr* e, const Type* ty) {
    size_t cnt = count_gc_ptrs_in_type(ty);
    if (cnt > 0) {
        fctx.temp_root_slots[e] = TempRootRange{fctx.temp_root_cursor, cnt};
        fctx.temp_root_cursor += cnt;
        if (fctx.temp_root_cursor > fctx.temp_root_count) {
            fctx.temp_root_count = fctx.temp_root_cursor;
        }
    }
}

// Reports whether code that runs after variable e is read, but before its value
// is used, can overwrite the variable. Only its own function assigns to a local
// variable that has not escaped, and it does so in separate statements.
bool CodegenImpl::can_be_overwritten(const Expr* e) const {
    if (sema_.uses_spawn) return true;
    const auto decl = sema_.expr_var_decls.find(e);
    return decl == sema_.expr_var_decls.end() || decl->second == nullptr || sema_.escaped_vars.contains(decl->second);
}

// An assignment evaluates the operands of its target before its value.
void CodegenImpl::count_roots_in_target(const Expr* target, FuncCtx& fctx) {
    if (const auto* index = std::get_if<IndexExpr>(&target->node)) {
        count_roots_in_expr(index->base.get(), fctx);
        count_roots_in_expr(index->index.get(), fctx);
    } else if (const auto* field = std::get_if<FieldExpr>(&target->node)) {
        if (sema_.qualified_globals.contains(field)) return;
        if (sema_.fields.at(field).auto_deref) {
            count_roots_in_expr(field->base.get(), fctx);
        } else {
            count_roots_in_target(field->base.get(), fctx);
        }
    } else if (const auto* unary = std::get_if<UnaryExpr>(&target->node)) {
        count_roots_in_expr(unary->operand.get(), fctx);
    }
}

void CodegenImpl::count_roots_in_expr(const Expr* e, FuncCtx& fctx, bool need_self_root) {
    if (!e) return;
    const bool has_iface_coercion = sema_.iface_coercions.contains(e);
    const auto tuple_coercion = sema_.any_tuple_coercions.find(e);
    const bool raw_need_root = need_self_root || has_iface_coercion || tuple_coercion != sema_.any_tuple_coercions.end();
    if (sema_.comptime_expr_values.contains(e)) {
        if (need_self_root && has_iface_coercion) {
            fctx.iface_temp_root_slots[e] = fctx.temp_root_cursor++;
            if (fctx.temp_root_cursor > fctx.temp_root_count) {
                fctx.temp_root_count = fctx.temp_root_cursor;
            }
        }
        return;
    }
    if (sema_.comptime_field_access.contains(e)) {
        const auto& call = std::get<CallExpr>(e->node);
        count_roots_in_expr(call.args[0].get(), fctx);
        if (raw_need_root) {
            add_temp_root_range(fctx, e, sema_.expr_types.at(e));
        }
        if (need_self_root && has_iface_coercion) {
            fctx.iface_temp_root_slots[e] = fctx.temp_root_cursor++;
            if (fctx.temp_root_cursor > fctx.temp_root_count) {
                fctx.temp_root_count = fctx.temp_root_cursor;
            }
        }
        return;
    }
    std::visit([&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, UnaryExpr>) {
            if (is_struct_lit_addr(node)) {
                // The literal's value stays rooted while its box is allocated.
                count_roots_in_expr(node.operand.get(), fctx, true);
                if (raw_need_root) {
                    add_temp_root_range(fctx, e, sema_.expr_types.at(e));
                }
                return;
            }
            count_roots_in_expr(node.operand.get(), fctx);
            if (raw_need_root && node.op == TokenKind::Star) {
                add_temp_root_range(fctx, e, sema_.expr_types.at(e));
            }
        } else if constexpr (std::is_same_v<T, BinaryExpr>) {
            const bool rhs_gc = node.rhs && expr_may_gc(*node.rhs);
            count_roots_in_expr(node.lhs.get(), fctx, rhs_gc);
            count_roots_in_expr(node.rhs.get(), fctx, false);
            if (raw_need_root) {
                if (auto it = sema_.expr_types.find(e);
                    it != sema_.expr_types.end() && it->second && it->second->is_string()) {
                    add_temp_root_range(fctx, e, it->second);
                }
            }
        } else if constexpr (std::is_same_v<T, FieldExpr>) {
            count_roots_in_expr(node.base.get(), fctx, sema_.bound_methods.contains(&node));
            if (raw_need_root) {
                if (auto it = sema_.expr_types.find(e); it != sema_.expr_types.end()) {
                    add_temp_root_range(fctx, e, it->second);
                }
            }
        } else if constexpr (std::is_same_v<T, GenericInstExpr>) {
            if (const auto* fe = std::get_if<FieldExpr>(&node.target->node)) {
                count_roots_in_expr(fe->base.get(), fctx);
            }
            if (raw_need_root) {
                if (auto it = sema_.expr_types.find(e); it != sema_.expr_types.end()) {
                    add_temp_root_range(fctx, e, it->second);
                }
            }
        } else if constexpr (std::is_same_v<T, TryExpr>) {
            count_roots_in_expr(node.operand.get(), fctx, false);
            if (raw_need_root) {
                if (auto it = sema_.expr_types.find(e);
                    it != sema_.expr_types.end() && it->second && !it->second->is_void()) {
                    add_temp_root_range(fctx, e, it->second);
                }
            }
        } else if constexpr (std::is_same_v<T, CatchExpr>) {
            count_roots_in_expr(node.lhs.get(), fctx, false);
            if (raw_need_root) {
                if (auto it = sema_.expr_types.find(e);
                    it != sema_.expr_types.end() && it->second && !it->second->is_void()) {
                    add_temp_root_range(fctx, e, it->second);
                }
            }
        } else if constexpr (std::is_same_v<T, OrExpr>) {
            count_roots_in_expr(node.lhs.get(), fctx, false);
            if (node.fallback_expr) {
                count_roots_in_expr(node.fallback_expr.get(), fctx, false);
            }
            if (raw_need_root) {
                if (auto it = sema_.expr_types.find(e);
                    it != sema_.expr_types.end() && it->second && !it->second->is_void()) {
                    add_temp_root_range(fctx, e, it->second);
                }
            }
        } else if constexpr (std::is_same_v<T, FuncLitExpr>) {
            if (raw_need_root) {
                if (auto cit = sema_.closure_captures.find(&node);
                    cit != sema_.closure_captures.end() && !cit->second.empty()) {
                    add_temp_root_range(fctx, e, sema_.expr_types.at(e));
                }
            }
        } else if constexpr (std::is_same_v<T, StructLitExpr>) {
            for (const auto& f : node.fields) {
                count_roots_in_expr(f.value.get(), fctx);
            }
            if (raw_need_root) {
                add_temp_root_range(fctx, e, sema_.expr_types.at(e));
            }
        } else if constexpr (std::is_same_v<T, SliceLitExpr>) {
            for (const auto& el : node.elems) {
                count_roots_in_expr(el.get(), fctx);
            }
            add_temp_root_range(fctx, e, sema_.expr_types.at(e));
        } else if constexpr (std::is_same_v<T, ArrayLitExpr>) {
            for (const auto& el : node.elems) {
                count_roots_in_expr(el.get(), fctx);
            }
        } else if constexpr (std::is_same_v<T, SliceConvExpr>) {
            count_roots_in_expr(node.arg.get(), fctx);
            if (raw_need_root) {
                add_temp_root_range(fctx, e, sema_.expr_types.at(e));
            }
        } else if constexpr (std::is_same_v<T, MapLitExpr>) {
            for (const auto& en : node.entries) {
                count_roots_in_expr(en.key.get(), fctx);
                count_roots_in_expr(en.val.get(), fctx);
            }
            add_temp_root_range(fctx, e, sema_.expr_types.at(e));
        } else if constexpr (std::is_same_v<T, NewExpr>) {
            if (raw_need_root) {
                add_temp_root_range(fctx, e, sema_.expr_types.at(e));
            }
        } else if constexpr (std::is_same_v<T, MakeExpr>) {
            for (const auto& a : node.args) {
                count_roots_in_expr(a.get(), fctx);
            }
            if (raw_need_root) {
                add_temp_root_range(fctx, e, sema_.expr_types.at(e));
            }
        } else if constexpr (std::is_same_v<T, IndexExpr>) {
            const bool idx_gc = node.index && expr_may_gc(*node.index);
            count_roots_in_expr(node.base.get(), fctx, idx_gc);
            count_roots_in_expr(node.index.get(), fctx);
            if (raw_need_root) {
                add_temp_root_range(fctx, e, sema_.expr_types.at(e));
            }
        } else if constexpr (std::is_same_v<T, SliceExpr>) {
            const bool bounds_gc = (node.low && expr_may_gc(*node.low)) ||
                                   (node.high && expr_may_gc(*node.high));
            count_roots_in_expr(node.base.get(), fctx, bounds_gc);
            if (node.low) count_roots_in_expr(node.low.get(), fctx);
            if (node.high) count_roots_in_expr(node.high.get(), fctx);
            if (raw_need_root) {
                add_temp_root_range(fctx, e, sema_.expr_types.at(e));
            }
        } else if constexpr (std::is_same_v<T, CallExpr>) {
            const ResolvedCall& rc = sema_.calls.at(&node);
            if (rc.kind == ResolvedCall::Kind::ClosureCall) {
                count_roots_in_expr(node.callee.get(), fctx);
            } else if (rc.kind == ResolvedCall::Kind::Method ||
                       rc.kind == ResolvedCall::Kind::InterfaceCall) {
                const FieldExpr* fe = std::get_if<FieldExpr>(&node.callee->node);
                if (!fe) {
                    if (const auto* gi = std::get_if<GenericInstExpr>(&node.callee->node)) {
                        fe = std::get_if<FieldExpr>(&gi->target->node);
                    }
                }
                if (fe != nullptr) {
                    count_roots_in_expr(fe->base.get(), fctx);
                }
            }
            for (const auto& arg : node.args) {
                count_roots_in_expr(arg.get(), fctx);
                // Keep evaluated strings alive through later arguments and the result allocation.
                if (rc.kind == ResolvedCall::Kind::BuiltinFmtSprintf &&
                    sema_.expr_types.at(arg.get())->is_string() && !fctx.temp_root_slots.contains(arg.get())) {
                    add_temp_root_range(fctx, arg.get(), sema_.types.string_t());
                }
            }
            if (raw_need_root || rc.kind == ResolvedCall::Kind::BuiltinAppend ||
                rc.kind == ResolvedCall::Kind::BuiltinGrow) {
                add_temp_root_range(fctx, e, sema_.expr_types.at(e));
            }
        } else if constexpr (std::is_same_v<T, IdentExpr>) {
            if (has_iface_coercion || (need_self_root && (fctx.root_variables || can_be_overwritten(e)))) {
                if (auto it = sema_.expr_types.find(e); it != sema_.expr_types.end()) {
                    add_temp_root_range(fctx, e, it->second);
                }
            }
        }
    }, e->node);
    if (tuple_coercion != sema_.any_tuple_coercions.end()) {
        const auto& original = sema_.expr_types.at(e)->tuple_elems;
        const auto& coerced = tuple_coercion->second->tuple_elems;
        fctx.any_tuple_root_slots[e] = fctx.temp_root_cursor;
        for (size_t i = 0; i < original.size(); ++i) {
            if (original[i] != coerced[i]) ++fctx.temp_root_cursor;
        }
        fctx.temp_root_count = std::max(fctx.temp_root_count, fctx.temp_root_cursor);
    }
    if (need_self_root && has_iface_coercion) {
        fctx.iface_temp_root_slots[e] = fctx.temp_root_cursor++;
        if (fctx.temp_root_cursor > fctx.temp_root_count) {
            fctx.temp_root_count = fctx.temp_root_cursor;
        }
    }
}

void CodegenImpl::prescan_expr_var_roots(const Expr* e, FuncCtx& fctx) {
    if (!e) return;
    std::visit([&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, UnaryExpr>) {
            prescan_expr_var_roots(node.operand.get(), fctx);
        } else if constexpr (std::is_same_v<T, BinaryExpr>) {
            prescan_expr_var_roots(node.lhs.get(), fctx);
            prescan_expr_var_roots(node.rhs.get(), fctx);
        } else if constexpr (std::is_same_v<T, CallExpr>) {
            prescan_expr_var_roots(node.callee.get(), fctx);
            for (const auto& a : node.args) prescan_expr_var_roots(a.get(), fctx);
        } else if constexpr (std::is_same_v<T, FieldExpr>) {
            prescan_expr_var_roots(node.base.get(), fctx);
        } else if constexpr (std::is_same_v<T, StructLitExpr>) {
            for (const auto& f : node.fields) prescan_expr_var_roots(f.value.get(), fctx);
        } else if constexpr (std::is_same_v<T, SliceLitExpr>) {
            for (const auto& el : node.elems) prescan_expr_var_roots(el.get(), fctx);
        } else if constexpr (std::is_same_v<T, ArrayLitExpr>) {
            for (const auto& el : node.elems) prescan_expr_var_roots(el.get(), fctx);
        } else if constexpr (std::is_same_v<T, SliceConvExpr>) {
            prescan_expr_var_roots(node.arg.get(), fctx);
        } else if constexpr (std::is_same_v<T, MapLitExpr>) {
            for (const auto& en : node.entries) {
                prescan_expr_var_roots(en.key.get(), fctx);
                prescan_expr_var_roots(en.val.get(), fctx);
            }
        } else if constexpr (std::is_same_v<T, MakeExpr>) {
            for (const auto& a : node.args) prescan_expr_var_roots(a.get(), fctx);
        } else if constexpr (std::is_same_v<T, IndexExpr>) {
            prescan_expr_var_roots(node.base.get(), fctx);
            prescan_expr_var_roots(node.index.get(), fctx);
        } else if constexpr (std::is_same_v<T, SliceExpr>) {
            prescan_expr_var_roots(node.base.get(), fctx);
            if (node.low) prescan_expr_var_roots(node.low.get(), fctx);
            if (node.high) prescan_expr_var_roots(node.high.get(), fctx);
        } else if constexpr (std::is_same_v<T, GenericInstExpr>) {
            prescan_expr_var_roots(node.target.get(), fctx);
        } else if constexpr (std::is_same_v<T, TryExpr>) {
            prescan_expr_var_roots(node.operand.get(), fctx);
        } else if constexpr (std::is_same_v<T, CatchExpr>) {
            prescan_expr_var_roots(node.lhs.get(), fctx);
            const CatchExprInfo& info = sema_.catch_exprs.at(e);
            if (!info.err_binding.empty() && info.err_binding != "_") {
                fctx.var_root_count += count_var_roots(e, sema_.types.error_t());
            }
            for (const auto& sub : node.handler->stmts) {
                prescan_stmt(sub.get(), fctx);
            }
        } else if constexpr (std::is_same_v<T, OrExpr>) {
            prescan_expr_var_roots(node.lhs.get(), fctx);
            if (node.fallback_expr) {
                prescan_expr_var_roots(node.fallback_expr.get(), fctx);
            }
            if (node.fallback_block) {
                for (const auto& sub : node.fallback_block->stmts) {
                    prescan_stmt(sub.get(), fctx);
                }
            }
        }
    }, e->node);
}

void CodegenImpl::prescan_stmt(const Stmt* s, FuncCtx& fctx) {
    if (!s) return;
    const uint64_t base_cursor = fctx.temp_root_cursor;
    std::visit([&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, std::unique_ptr<BlockStmt>>) {
            for (const auto& sub : node->stmts) prescan_stmt(sub.get(), fctx);
        } else if constexpr (std::is_same_v<T, VarStmt>) {
            const Type* ty = sema_.stmt_types.at(s);
            if (node.name != "_") {
                fctx.var_root_count += count_var_roots(s, ty);
            }
            if (node.init) {
                prescan_expr_var_roots(node.init.get(), fctx);
                if (expr_may_gc(*node.init)) {
                    count_roots_in_expr(node.init.get(), fctx, false);
                }
            }
            fctx.temp_root_cursor = base_cursor;
        } else if constexpr (std::is_same_v<T, ConstStmt>) {
            const Type* ty = sema_.stmt_types.at(s);
            const bool is_comptime_const =
                node.init && sema_.comptime_expr_values.contains(node.init.get()) && !sema_.escaped_vars.contains(s);
            if (node.name != "_" && !is_comptime_const) {
                fctx.var_root_count += count_var_roots(s, ty);
            }
            if (node.init && !is_comptime_const) {
                prescan_expr_var_roots(node.init.get(), fctx);
                if (expr_may_gc(*node.init)) {
                    count_roots_in_expr(node.init.get(), fctx, false);
                }
            }
            fctx.temp_root_cursor = base_cursor;
        } else if constexpr (std::is_same_v<T, ShortVarStmt>) {
            const Type* ty = sema_.stmt_types.at(s);
            fctx.var_root_count += count_var_roots(s, ty);
            prescan_expr_var_roots(node.init.get(), fctx);
            if (expr_may_gc(*node.init)) {
                count_roots_in_expr(node.init.get(), fctx, false);
            }
            fctx.temp_root_cursor = base_cursor;
        } else if constexpr (std::is_same_v<T, CommaOkStmt>) {
            prescan_expr_var_roots(node.map_expr.get(), fctx);
            prescan_expr_var_roots(node.key_expr.get(), fctx);
            count_roots_in_expr(node.map_expr.get(), fctx);
            count_roots_in_expr(node.key_expr.get(), fctx);
            if (node.is_short_decl && node.val_name != "_") {
                const Type* vty = sema_.stmt_types.at(s);
                fctx.var_root_count += count_var_roots(s, vty);
            }
            if (node.is_short_decl && node.ok_name != "_") {
                fctx.var_root_count += count_var_roots(&node.ok_name, sema_.types.bool_t());
            }
            fctx.temp_root_cursor = base_cursor;
        } else if constexpr (std::is_same_v<T, MultiAssignStmt>) {
            if (node.is_short_decl) {
                const auto& rhs_tys = sema_.multi_stmt_types.at(s);
                for (size_t i = 0; i < node.targets.size(); ++i) {
                    const auto& id = std::get<IdentExpr>(node.targets[i]->node);
                    if (id.name != "_" && !sema_.multi_redecl_targets.contains(node.targets[i].get())) {
                        fctx.var_root_count += count_var_roots(node.targets[i].get(), rhs_tys[i]);
                    }
                }
            } else {
                for (const auto& tg : node.targets) {
                    prescan_expr_var_roots(tg.get(), fctx);
                    count_roots_in_expr(tg.get(), fctx);
                }
            }
            // An assignment can overwrite a variable whose old value a later target still needs.
            fctx.root_variables = std::ranges::any_of(node.targets, [&](const auto& target) {
                return is_map_element(*target) || expr_may_gc(*target);
            });
            for (const auto& v : node.values) {
                prescan_expr_var_roots(v.get(), fctx);
                count_roots_in_expr(v.get(), fctx, node.values.size() > 1 || node.targets.size() > 1);
            }
            fctx.root_variables = false;
            fctx.temp_root_cursor = base_cursor;
        } else if constexpr (std::is_same_v<T, AssignStmt>) {
            prescan_expr_var_roots(node.target.get(), fctx);
            prescan_expr_var_roots(node.value.get(), fctx);
            if (expr_may_gc(*node.target) || expr_may_gc(*node.value)) {
                count_roots_in_target(node.target.get(), fctx);
                count_roots_in_expr(node.value.get(), fctx, false);
            }
            fctx.temp_root_cursor = base_cursor;
        } else if constexpr (std::is_same_v<T, IncDecStmt>) {
            prescan_expr_var_roots(node.target.get(), fctx);
            if (expr_may_gc(*node.target)) {
                count_roots_in_expr(node.target.get(), fctx);
            }
            fctx.temp_root_cursor = base_cursor;
        } else if constexpr (std::is_same_v<T, IfStmt>) {
            if (node.init) {
                prescan_stmt(node.init.get(), fctx);
                fctx.temp_root_cursor = base_cursor;
            }
            prescan_expr_var_roots(node.cond.get(), fctx);
            if (expr_may_gc(*node.cond)) {
                count_roots_in_expr(node.cond.get(), fctx);
                fctx.temp_root_cursor = base_cursor;
            }
            for (const auto& sub : node.then_block->stmts) prescan_stmt(sub.get(), fctx);
            fctx.temp_root_cursor = base_cursor;
            if (node.else_stmt) {
                prescan_stmt(node.else_stmt.get(), fctx);
                fctx.temp_root_cursor = base_cursor;
            }
        } else if constexpr (std::is_same_v<T, ForStmt>) {
            if (node.init) {
                prescan_stmt(node.init.get(), fctx);
                fctx.temp_root_cursor = base_cursor;
            }
            if (node.cond) {
                prescan_expr_var_roots(node.cond.get(), fctx);
                if (expr_may_gc(*node.cond)) {
                    count_roots_in_expr(node.cond.get(), fctx);
                    fctx.temp_root_cursor = base_cursor;
                }
            }
            if (node.post) {
                prescan_stmt(node.post.get(), fctx);
                fctx.temp_root_cursor = base_cursor;
            }
            for (const auto& sub : node.body->stmts) prescan_stmt(sub.get(), fctx);
            fctx.temp_root_cursor = base_cursor;
        } else if constexpr (std::is_same_v<T, ForRangeStmt>) {
            prescan_expr_var_roots(node.iterable.get(), fctx);
            if (auto pit = sema_.push_iters.find(s); pit != sema_.push_iters.end()) {
                fctx.root_variables = true;
                count_roots_in_expr(node.iterable.get(), fctx);
                fctx.root_variables = false;
                fctx.push_iter_env_slots[s] = fctx.temp_root_cursor++;
                if (fctx.temp_root_cursor > fctx.temp_root_count) {
                    fctx.temp_root_count = fctx.temp_root_cursor;
                }
                if (pit->second.has_defer) {
                    fctx.has_defers = true;
                }
                fctx.temp_root_cursor = base_cursor;
                return;
            }
            // The body can overwrite the variable that the loop ranges over.
            fctx.root_variables = block_may_gc(*node.body);
            count_roots_in_expr(node.iterable.get(), fctx);
            fctx.root_variables = false;
            const Type* iter_ty = sema_.stmt_types.at(s);
            const Type* k_ty = iter_ty->is_map() ? iter_ty->key
                                                 : (iter_ty->is_plain_integer() ? iter_ty : sema_.types.i64_t());
            const Type* v_ty = iter_ty->is_slice() || iter_ty->is_array()
                                   ? iter_ty->elem
                                   : (iter_ty->is_map() ? iter_ty->val : sema_.types.u8_t());
            if (node.has_key && node.key_name != "_") {
                fctx.var_root_count += count_var_roots(s, k_ty);
            }
            if (node.val_name.has_value() && *node.val_name != "_") {
                fctx.var_root_count += count_var_roots(&node.val_name, v_ty);
            }
            for (const auto& sub : node.body->stmts) prescan_stmt(sub.get(), fctx);
            fctx.temp_root_cursor = base_cursor;
        } else if constexpr (std::is_same_v<T, SwitchStmt>) {
            if (node.init) {
                prescan_stmt(node.init.get(), fctx);
                fctx.temp_root_cursor = base_cursor;
            }
            if (node.tag) {
                prescan_expr_var_roots(node.tag.get(), fctx);
                count_roots_in_expr(node.tag.get(), fctx);
            }
            for (const SwitchCase* c : sema_.resolved_switch_cases.at(s).cases) {
                for (const auto& ce : c->exprs) {
                    prescan_expr_var_roots(ce.get(), fctx);
                    count_roots_in_expr(ce.get(), fctx);
                }
                for (const auto& bs : c->body) prescan_stmt(bs.get(), fctx);
            }
            fctx.temp_root_cursor = base_cursor;
        } else if constexpr (std::is_same_v<T, DeferStmt>) {
            fctx.has_defers = true;
            if (!fctx.has_delayed_calls) {
                fctx.has_delayed_calls = true;
                ++fctx.var_root_count;
            }
            prescan_expr_var_roots(node.call.get(), fctx);
            const auto& call = std::get<CallExpr>(node.call->node);
            const CallReceiver receiver = call_receiver(call, sema_.calls.at(&call));
            count_roots_in_expr(receiver.expr, fctx, false);
            for (const auto& arg : call.args) {
                count_roots_in_expr(arg.get(), fctx, sema_.expr_types.at(arg.get())->is_tuple());
            }
            fctx.temp_root_cursor = base_cursor;
        } else if constexpr (std::is_same_v<T, ReturnStmt>) {
            for (const auto& v : node.values) {
                prescan_expr_var_roots(v.get(), fctx);
            }
            bool any_gc = false;
            for (const auto& v : node.values) {
                if (expr_may_gc(*v)) {
                    any_gc = true;
                    break;
                }
            }
            if (any_gc) {
                for (const auto& v : node.values) {
                    count_roots_in_expr(v.get(), fctx, node.values.size() > 1);
                }
            }
            fctx.temp_root_cursor = base_cursor;
        } else if constexpr (std::is_same_v<T, ComptimeIfStmt>) {
            if (sema_.comptime_if_taken.at(s)) {
                for (const auto& sub : node.then_block->stmts) {
                    prescan_stmt(sub.get(), fctx);
                }
            } else if (node.else_stmt) {
                prescan_stmt(node.else_stmt.get(), fctx);
            }
        } else if constexpr (std::is_same_v<T, ComptimeForStmt>) {
            for (const auto& blk : sema_.comptime_unrolled_blocks.at(s)) {
                for (const auto& sub : blk->stmts) {
                    prescan_stmt(sub.get(), fctx);
                }
            }
        } else if constexpr (std::is_same_v<T, ExprStmt>) {
            prescan_expr_var_roots(node.expr.get(), fctx);
            if (expr_may_gc(*node.expr)) {
                count_roots_in_expr(node.expr.get(), fctx, false);
            }
            fctx.temp_root_cursor = base_cursor;
        }
    }, s->node);
}

} // namespace baf_lang::codegen_detail
