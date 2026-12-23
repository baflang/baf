#include "codegen/llvm_codegen_internal.hpp"

#include <type_traits>

namespace baf_lang::codegen_detail {

void CodegenImpl::emit_block(const BlockStmt& blk, FuncCtx& fctx) {
    llvm::DIScope* outer_scope = begin_debug_block(fctx, blk.span);
    fctx.scopes.emplace_back();
    for (const auto& s : blk.stmts) {
        if (builder_.GetInsertBlock()->hasTerminator()) {
            break;
        }
        emit_stmt(*s, fctx);
    }
    if (!builder_.GetInsertBlock()->hasTerminator()) {
        clear_scope_roots(fctx, fctx.scopes.back());
    }
    fctx.scopes.pop_back();
    fctx.di_scope = outer_scope;
}

void CodegenImpl::emit_stmt(const Stmt& stmt, FuncCtx& fctx) {
    SpanScope span_scope(*this, fctx, stmt.span);
    std::visit([&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, std::unique_ptr<BlockStmt>>) {
            emit_block(*node, fctx);
        } else if constexpr (std::is_same_v<T, VarStmt>) {
            const Type* ty = sema_.stmt_types.at(&stmt);
            if (node.name == "_") {
                if (node.init) (void)emit_expr(node.init.get(), fctx);
                clear_temp_roots(fctx);
                return;
            }
            VarStorage vs = alloc_local_var(fctx, node.name, ty, &stmt, stmt.span);
            llvm::Value* val = node.init
                                   ? emit_expr(node.init.get(), fctx)
                                   : llvm::Constant::getNullValue(to_llvm_type(ty));
            builder_.CreateStore(val, get_var_addr(vs));
            sync_struct_roots(fctx, vs);
            fctx.scopes.back().emplace(node.name, vs);
            clear_temp_roots(fctx);
        } else if constexpr (std::is_same_v<T, ConstStmt>) {
            const Type* ty = sema_.stmt_types.at(&stmt);
            const bool is_comptime_const =
                node.init && sema_.comptime_expr_values.contains(node.init.get()) && !sema_.escaped_vars.contains(&stmt);
            llvm::Value* val = emit_expr(node.init.get(), fctx);
            if (is_comptime_const) {
                VarStorage vs;
                vs.ptr = create_entry_alloca(fctx, to_llvm_type(ty), node.name);
                vs.type = ty;
                builder_.CreateStore(val, vs.ptr);
                if (node.name != "_") {
                    fctx.scopes.back().emplace(node.name, vs);
                }
            } else {
                VarStorage vs = alloc_local_var(fctx, node.name, ty, &stmt, stmt.span);
                builder_.CreateStore(val, get_var_addr(vs));
                sync_struct_roots(fctx, vs);
                if (node.name != "_") {
                    fctx.scopes.back().emplace(node.name, vs);
                }
            }
            clear_temp_roots(fctx);
        } else if constexpr (std::is_same_v<T, ShortVarStmt>) {
            const Type* ty = sema_.stmt_types.at(&stmt);
            VarStorage vs = alloc_local_var(fctx, node.name, ty, &stmt, stmt.span);
            llvm::Value* val = emit_expr(node.init.get(), fctx);
            if (auto eb = sema_.enum_payload_bindings.find(&stmt); eb != sema_.enum_payload_bindings.end()) {
                val = emit_enum_payload(val, eb->second.first, eb->second.second, fctx);
            }
            if (sema_.type_switch_bindings.contains(&stmt)) {
                // The case's test already matched the dynamic type against ty.
                const Type* tag_ty = sema_.expr_types.at(node.init.get());
                llvm::Value* data = builder_.CreateExtractValue(val, 1, "tsw.data");
                if (ty->is_interface()) {
                    if (auto it = fctx.type_switch_itabs.find(&stmt); it != fctx.type_switch_itabs.end()) {
                        val = llvm::UndefValue::get(baf_iface_ty_);
                        val = builder_.CreateInsertValue(val, it->second, 0);
                        val = builder_.CreateInsertValue(val, data, 1);
                    } else {
                        val = emit_convert_interface(val, tag_ty, ty);
                    }
                } else if (ty->is_pointer()) {
                    val = data;
                } else {
                    val = builder_.CreateLoad(to_llvm_type(ty), data, "tsw.value");
                }
            }
            builder_.CreateStore(val, get_var_addr(vs));
            sync_struct_roots(fctx, vs);
            fctx.scopes.back().emplace(node.name, vs);
            clear_temp_roots(fctx);
        } else if constexpr (std::is_same_v<T, CommaOkStmt>) {
            const Type* mty = sema_.expr_types.at(node.map_expr.get());
            llvm::Value* map_ptr = emit_expr(node.map_expr.get(), fctx);
            llvm::Value* key_val = emit_map_probe_key(mty, node.key_expr.get(), fctx);
            const auto [loaded_val, ok_val] = emit_map_get(fctx, mty, map_ptr, key_val);

            if (node.is_short_decl) {
                if (node.val_name != "_") {
                    VarStorage vs = alloc_local_var(fctx, node.val_name, mty->val, &stmt, stmt.span);
                    builder_.CreateStore(loaded_val, get_var_addr(vs));
                    sync_struct_roots(fctx, vs);
                    fctx.scopes.back().emplace(node.val_name, vs);
                }
                if (node.ok_name != "_") {
                    VarStorage os = alloc_local_var(fctx, node.ok_name, sema_.types.bool_t(), &node.ok_name, stmt.span);
                    builder_.CreateStore(ok_val, get_var_addr(os));
                    fctx.scopes.back().emplace(node.ok_name, os);
                }
            } else {
                if (node.val_name != "_") {
                    const VarStorage* vs = lookup_storage(fctx, node.val_name);
                    builder_.CreateStore(loaded_val, get_var_addr(*vs));
                    sync_struct_roots(fctx, *vs);
                }
                if (node.ok_name != "_") {
                    const VarStorage* os = lookup_storage(fctx, node.ok_name);
                    builder_.CreateStore(ok_val, get_var_addr(*os));
                }
            }
            clear_temp_roots(fctx);
        } else if constexpr (std::is_same_v<T, MultiAssignStmt>) {
            emit_multi_assign(stmt, node, fctx);
        } else if constexpr (std::is_same_v<T, AssignStmt>) {
            if (const auto* id = std::get_if<IdentExpr>(&node.target->node); id && id->name == "_") {
                (void)emit_expr(node.value.get(), fctx);
                clear_temp_roots(fctx);
                return;
            }
            // Special handling for map index assignment: m[k] = v / m[k] += v
            if (const auto* idx = std::get_if<IndexExpr>(&node.target->node)) {
                const Type* base_ty = sema_.expr_types.at(idx->base.get());
                if (base_ty->is_map()) {
                    llvm::Value* map_ptr = emit_expr(idx->base.get(), fctx);
                    llvm::Value* key_val = emit_expr(idx->index.get(), fctx);
                    // The RHS can mutate the map. Get the slot after evaluating it.
                    llvm::Value* rhs_val = emit_expr(node.value.get(), fctx);
                    if (node.op == TokenKind::Assign) {
                        emit_map_call(base_ty, &MapFuncs::set, {map_ptr, key_val, rhs_val});
                    } else if (base_ty->val->is_integer() &&
                               (node.op == TokenKind::PlusAssign || node.op == TokenKind::MinusAssign)) {
                        llvm::Value* slot = emit_map_call(base_ty, &MapFuncs::slot, {map_ptr, key_val}, "map.slot");
                        llvm::Value* cur = builder_.CreateLoad(to_llvm_type(base_ty->val), slot);
                        builder_.CreateStore(emit_compound_op(node.op, base_ty->val, cur, rhs_val, fctx), slot);
                    } else {
                        // The operation can panic or allocate, so leave the map alone until it is done.
                        llvm::Value* cur = emit_map_get(fctx, base_ty, map_ptr, key_val).first;
                        llvm::Value* updated = emit_compound_op(node.op, base_ty->val, cur, rhs_val, fctx);
                        emit_map_call(base_ty, &MapFuncs::set, {map_ptr, key_val, updated});
                    }
                    clear_temp_roots(fctx);
                    return;
                }
            }

            const VarStorage* root_sync_vs = nullptr;
            llvm::Value* lhs_ptr = emit_lvalue(node.target.get(), fctx, &root_sync_vs);
            const Type* lhs_ty = sema_.expr_types.at(node.target.get());
            llvm::Value* rhs_val = emit_expr(node.value.get(), fctx);
            if (node.op == TokenKind::Assign) {
                builder_.CreateStore(rhs_val, lhs_ptr);
            } else {
                llvm::Value* cur = builder_.CreateLoad(to_llvm_type(lhs_ty), lhs_ptr);
                llvm::Value* updated = emit_compound_op(node.op, lhs_ty, cur, rhs_val, fctx);
                builder_.CreateStore(updated, lhs_ptr);
            }
            if (root_sync_vs != nullptr) {
                sync_struct_roots(fctx, *root_sync_vs);
            }
            clear_temp_roots(fctx);
        } else if constexpr (std::is_same_v<T, IncDecStmt>) {
            if (const auto* idx = std::get_if<IndexExpr>(&node.target->node)) {
                const Type* base_ty = sema_.expr_types.at(idx->base.get());
                if (base_ty->is_map()) {
                    llvm::Value* map_ptr = emit_expr(idx->base.get(), fctx);
                    llvm::Value* key_val = emit_expr(idx->index.get(), fctx);
                    llvm::Value* slot = emit_map_call(base_ty, &MapFuncs::slot, {map_ptr, key_val}, "map.slot");
                    llvm::Value* cur = builder_.CreateLoad(to_llvm_type(base_ty->val), slot);
                    builder_.CreateStore(emit_inc_dec(node.op, base_ty->val, cur), slot);
                    clear_temp_roots(fctx);
                    return;
                }
            }
            const VarStorage* root_sync_vs = nullptr;
            llvm::Value* ptr = emit_lvalue(node.target.get(), fctx, &root_sync_vs);
            const Type* ty = sema_.expr_types.at(node.target.get());
            llvm::Value* cur = builder_.CreateLoad(to_llvm_type(ty), ptr);
            llvm::Value* updated = emit_inc_dec(node.op, ty, cur);
            builder_.CreateStore(updated, ptr);
            clear_temp_roots(fctx);
        } else if constexpr (std::is_same_v<T, IfStmt>) {
            fctx.scopes.emplace_back();
            if (node.init) {
                emit_stmt(*node.init, fctx);
            }
            llvm::Value* cond = emit_expr(node.cond.get(), fctx);
            clear_temp_roots(fctx);
            auto* then_bb = llvm::BasicBlock::Create(*ctx_, "if.then", fctx.fn);
            auto* else_bb = node.else_stmt ? llvm::BasicBlock::Create(*ctx_, "if.else", fctx.fn) : nullptr;
            auto* merge_bb = llvm::BasicBlock::Create(*ctx_, "if.end", fctx.fn);

            builder_.CreateCondBr(cond, then_bb, else_bb ? else_bb : merge_bb);

            builder_.SetInsertPoint(then_bb);
            emit_block(*node.then_block, fctx);
            bool then_falls_through = !builder_.GetInsertBlock()->hasTerminator();
            if (then_falls_through) {
                builder_.CreateBr(merge_bb);
            }

            bool else_falls_through = true;
            if (else_bb != nullptr) {
                builder_.SetInsertPoint(else_bb);
                emit_stmt(*node.else_stmt, fctx);
                else_falls_through = !builder_.GetInsertBlock()->hasTerminator();
                if (else_falls_through) {
                    builder_.CreateBr(merge_bb);
                }
            }

            if (then_falls_through || else_falls_through) {
                builder_.SetInsertPoint(merge_bb);
                clear_scope_roots(fctx, fctx.scopes.back());
            } else {
                merge_bb->eraseFromParent();
            }
            fctx.scopes.pop_back();
        } else if constexpr (std::is_same_v<T, ForStmt>) {
            fctx.scopes.emplace_back();
            if (node.init) {
                emit_stmt(*node.init, fctx);
            }

            auto* cond_bb = llvm::BasicBlock::Create(*ctx_, "for.cond", fctx.fn);
            auto* body_bb = llvm::BasicBlock::Create(*ctx_, "for.body", fctx.fn);
            auto* post_bb = llvm::BasicBlock::Create(*ctx_, "for.post", fctx.fn);
            auto* end_bb = llvm::BasicBlock::Create(*ctx_, "for.end", fctx.fn);

            builder_.CreateBr(cond_bb);
            builder_.SetInsertPoint(cond_bb);
            if (node.cond) {
                llvm::Value* cond = emit_expr(node.cond.get(), fctx);
                clear_temp_roots(fctx);
                builder_.CreateCondBr(cond, body_bb, end_bb);
            } else {
                builder_.CreateBr(body_bb);
            }

            fctx.loop_stack.push_back(LoopTarget{end_bb, post_bb, fctx.scopes.size()});
            builder_.SetInsertPoint(body_bb);
            emit_block(*node.body, fctx);
            if (!builder_.GetInsertBlock()->hasTerminator()) {
                builder_.CreateBr(post_bb);
            }
            fctx.loop_stack.pop_back();

            builder_.SetInsertPoint(post_bb);
            if (node.post) {
                emit_stmt(*node.post, fctx);
            }
            emit_safepoint_poll(fctx);
            builder_.CreateBr(cond_bb);

            builder_.SetInsertPoint(end_bb);
            clear_scope_roots(fctx, fctx.scopes.back());
            fctx.scopes.pop_back();
        } else if constexpr (std::is_same_v<T, ForRangeStmt>) {
            emit_for_range(stmt, node, fctx);
        } else if constexpr (std::is_same_v<T, SwitchStmt>) {
            emit_switch_stmt(stmt, node, fctx);
        } else if constexpr (std::is_same_v<T, DeferStmt>) {
            emit_delayed_call(*node.call, fctx);
        } else if constexpr (std::is_same_v<T, ReturnStmt>) {
            llvm::Value* ret_val = nullptr;
            if (node.values.size() == 1) {
                llvm::Value* v = emit_expr(node.values[0].get(), fctx);
                if (fctx.return_type != nullptr && !fctx.return_type->is_void()) {
                    ret_val = v;
                }
            } else if (node.values.size() > 1) {
                llvm::Value* agg = llvm::UndefValue::get(to_llvm_type(fctx.return_type));
                for (size_t i = 0; i < node.values.size(); ++i) {
                    llvm::Value* ev = emit_expr(node.values[i].get(), fctx);
                    agg = builder_.CreateInsertValue(agg, ev, static_cast<unsigned>(i));
                }
                ret_val = agg;
            }
            if (builder_.GetInsertBlock()->hasTerminator()) {
                return;
            }
            if (fctx.iter_state_ptr != nullptr) {
                if (ret_val != nullptr && fctx.iter_ret_box_ptr != nullptr) {
                    builder_.CreateStore(ret_val, fctx.iter_ret_box_ptr);
                }
                builder_.CreateStore(builder_.getInt1(true), fctx.iter_ret_flag_ptr);
                builder_.CreateStore(llvm::ConstantInt::get(i32_ty_, 1), fctx.iter_state_ptr);
                fctx.active_temp_slots.clear();
                emit_pop_frame_if_needed(fctx);
                builder_.CreateRet(builder_.getInt1(false));
            } else if (fctx.has_defers) {
                if (ret_val != nullptr) {
                    builder_.CreateStore(ret_val, get_var_addr(*fctx.ret_storage));
                    sync_struct_roots(fctx, *fctx.ret_storage);
                }
                clear_temp_roots(fctx);
                builder_.CreateBr(fctx.defer_exit_bb);
            } else {
                fctx.active_temp_slots.clear();
                emit_pop_frame_if_needed(fctx);
                if (ret_val != nullptr) {
                    builder_.CreateRet(ret_val);
                } else {
                    builder_.CreateRetVoid();
                }
            }
        } else if constexpr (std::is_same_v<T, BreakStmt>) {
            clear_temp_roots(fctx);
            const LoopTarget& lt = fctx.loop_stack.back();
            for (size_t i = fctx.scopes.size(); i > lt.scope_depth; --i) {
                clear_scope_roots(fctx, fctx.scopes[i - 1]);
            }
            builder_.CreateBr(lt.break_bb);
        } else if constexpr (std::is_same_v<T, ContinueStmt>) {
            clear_temp_roots(fctx);
            const LoopTarget* lt = nullptr;
            for (auto it = fctx.loop_stack.rbegin(); it != fctx.loop_stack.rend(); ++it) {
                if (it->continue_bb != nullptr) {
                    lt = &(*it);
                    break;
                }
            }
            for (size_t i = fctx.scopes.size(); i > lt->scope_depth; --i) {
                clear_scope_roots(fctx, fctx.scopes[i - 1]);
            }
            builder_.CreateBr(lt->continue_bb);
        } else if constexpr (std::is_same_v<T, ComptimeIfStmt>) {
            if (sema_.comptime_if_taken.at(&stmt)) {
                emit_block(*node.then_block, fctx);
            } else if (node.else_stmt) {
                emit_stmt(*node.else_stmt, fctx);
            }
        } else if constexpr (std::is_same_v<T, ComptimeForStmt>) {
            for (const auto& blk : sema_.comptime_unrolled_blocks.at(&stmt)) {
                if (builder_.GetInsertBlock()->hasTerminator()) {
                    break;
                }
                emit_block(*blk, fctx);
            }
        } else if constexpr (std::is_same_v<T, ExprStmt>) {
            (void)emit_expr(node.expr.get(), fctx);
            if (builder_.GetInsertBlock()->hasTerminator()) {
                fctx.active_temp_slots.clear();
            } else {
                clear_temp_roots(fctx);
            }
        }
    }, stmt.node);
}

void CodegenImpl::emit_multi_assign(const Stmt& stmt, const MultiAssignStmt& node, FuncCtx& fctx) {
    const auto& rhs_tys = sema_.multi_stmt_types.at(&stmt);
    std::vector<llvm::Value*> rhs_vals;
    rhs_vals.reserve(node.targets.size());
    if (node.values.size() == 1 && sema_.expr_types.at(node.values[0].get())->is_tuple()) {
        const Type* tup_ty = sema_.expr_types.at(node.values[0].get());
        llvm::Value* tup = emit_expr(node.values[0].get(), fctx);
        for (size_t i = 0; i < node.targets.size(); ++i) {
            llvm::Value* ev = builder_.CreateExtractValue(tup, static_cast<unsigned>(i));
            const Type* dst_ty = nullptr;
            if (const auto* id = std::get_if<IdentExpr>(&node.targets[i]->node); id && id->name == "_") {
                rhs_vals.push_back(ev);
                continue;
            }
            if (node.is_short_decl) {
                const auto& id = std::get<IdentExpr>(node.targets[i]->node);
                if (sema_.multi_redecl_targets.contains(node.targets[i].get())) {
                    dst_ty = lookup_storage(fctx, id.name)->type;
                } else {
                    dst_ty = rhs_tys[i];
                }
            } else {
                dst_ty = sema_.expr_types.at(node.targets[i].get());
            }
            if (dst_ty && dst_ty->is_interface() && tup_ty->tuple_elems[i] != dst_ty) {
                ev = emit_box_interface(ev, tup_ty->tuple_elems[i], dst_ty, fctx, node.values[0]->span);
            }
            rhs_vals.push_back(ev);
        }
    } else {
        for (const auto& v : node.values) {
            rhs_vals.push_back(emit_expr(v.get(), fctx));
        }
    }

    for (size_t i = 0; i < node.targets.size(); ++i) {
        if (const auto* id = std::get_if<IdentExpr>(&node.targets[i]->node); id && id->name == "_") {
            continue;
        }
        if (node.is_short_decl) {
            const auto& id = std::get<IdentExpr>(node.targets[i]->node);
            if (sema_.multi_redecl_targets.contains(node.targets[i].get())) {
                const VarStorage* vs = lookup_storage(fctx, id.name);
                builder_.CreateStore(rhs_vals[i], get_var_addr(*vs));
                sync_struct_roots(fctx, *vs);
            } else {
                VarStorage vs = alloc_local_var(fctx, id.name, rhs_tys[i],
                                                node.targets[i].get(), node.targets[i]->span);
                builder_.CreateStore(rhs_vals[i], get_var_addr(vs));
                sync_struct_roots(fctx, vs);
                fctx.scopes.back().emplace(id.name, vs);
            }
        } else {
            if (const auto* idx = std::get_if<IndexExpr>(&node.targets[i]->node)) {
                const Type* base_ty = sema_.expr_types.at(idx->base.get());
                if (base_ty->is_map()) {
                    llvm::Value* map_ptr = emit_expr(idx->base.get(), fctx);
                    llvm::Value* key_val = emit_expr(idx->index.get(), fctx);
                    emit_map_call(base_ty, &MapFuncs::set, {map_ptr, key_val, rhs_vals[i]});
                    continue;
                }
            }
            const VarStorage* root_sync_vs = nullptr;
            llvm::Value* lhs_ptr = emit_lvalue(node.targets[i].get(), fctx, &root_sync_vs);
            builder_.CreateStore(rhs_vals[i], lhs_ptr);
            if (root_sync_vs != nullptr) {
                sync_struct_roots(fctx, *root_sync_vs);
            }
        }
    }
    clear_temp_roots(fctx);
}

llvm::Value* CodegenImpl::emit_inc_dec(TokenKind op, const Type* ty, llvm::Value* cur) {
    llvm::Type* lty = to_llvm_type(ty);
    if (ty->is_float()) {
        llvm::Value* one = llvm::ConstantFP::get(lty, 1.0);
        return (op == TokenKind::PlusPlus) ? builder_.CreateFAdd(cur, one) : builder_.CreateFSub(cur, one);
    }
    llvm::Value* one = llvm::ConstantInt::get(lty, 1);
    return (op == TokenKind::PlusPlus) ? builder_.CreateAdd(cur, one) : builder_.CreateSub(cur, one);
}

llvm::Value* CodegenImpl::emit_compound_op(TokenKind op, const Type* ty, llvm::Value* lhs, llvm::Value* rhs,
                                           FuncCtx& fctx) {
    if (ty->is_string() && op == TokenKind::PlusAssign) {
        return emit_string_concat(lhs, rhs, fctx);
    }
    if (ty->is_float()) {
        switch (op) {
        case TokenKind::PlusAssign: return builder_.CreateFAdd(lhs, rhs);
        case TokenKind::MinusAssign: return builder_.CreateFSub(lhs, rhs);
        case TokenKind::StarAssign: return builder_.CreateFMul(lhs, rhs);
        case TokenKind::SlashAssign: return builder_.CreateFDiv(lhs, rhs);
        default: break;
        }
    } else {
        switch (op) {
        case TokenKind::PlusAssign: return builder_.CreateAdd(lhs, rhs);
        case TokenKind::MinusAssign: return builder_.CreateSub(lhs, rhs);
        case TokenKind::StarAssign: return builder_.CreateMul(lhs, rhs);
        case TokenKind::SlashAssign: return emit_int_div_rem(fctx, TokenKind::Slash, ty, lhs, rhs);
        case TokenKind::PercentAssign: return emit_int_div_rem(fctx, TokenKind::Percent, ty, lhs, rhs);
        case TokenKind::AmpAssign: return builder_.CreateAnd(lhs, rhs);
        case TokenKind::PipeAssign: return builder_.CreateOr(lhs, rhs);
        case TokenKind::CaretAssign: return builder_.CreateXor(lhs, rhs);
        case TokenKind::ShlAssign: return emit_int_shift(fctx, TokenKind::Shl, ty, lhs, rhs);
        case TokenKind::ShrAssign: return emit_int_shift(fctx, TokenKind::Shr, ty, lhs, rhs);
        default: break;
        }
    }
    return lhs;
}

} // namespace baf_lang::codegen_detail
