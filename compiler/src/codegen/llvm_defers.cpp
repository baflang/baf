#include "codegen/llvm_codegen_internal.hpp"

#include <format>

namespace baf_lang::codegen_detail {

void CodegenImpl::emit_defer_exit_block(FuncCtx& fctx) {
    if (!fctx.has_defers || fctx.defer_exit_bb == nullptr) {
        return;
    }
    builder_.SetInsertPoint(fctx.defer_exit_bb);
    set_debug_location(fctx, SourceSpan{fctx.end_loc, fctx.end_loc});
    auto* loop_bb = llvm::BasicBlock::Create(*ctx_, "defer.loop", fctx.fn);
    auto* run_bb = llvm::BasicBlock::Create(*ctx_, "defer.run", fctx.fn);
    auto* done_bb = llvm::BasicBlock::Create(*ctx_, "defer.done", fctx.fn);

    builder_.CreateBr(loop_bb);
    builder_.SetInsertPoint(loop_bb);
    llvm::Value* cur_node = builder_.CreateLoad(ptr_ty_, fctx.defer_head_ptr, "defer.cur");
    llvm::Value* is_null = builder_.CreateICmpEQ(
        cur_node, llvm::ConstantPointerNull::get(ptr_ty_), "defer.empty");
    builder_.CreateCondBr(is_null, done_bb, run_bb);

    builder_.SetInsertPoint(run_bb);
    llvm::Value* thunk_ptr = builder_.CreateStructGEP(baf_defer_node_ty_, cur_node, 1, "defer.thunk_ptr");
    llvm::Value* thunk = builder_.CreateLoad(ptr_ty_, thunk_ptr, "defer.thunk");
    llvm::Value* env_ptr = builder_.CreateStructGEP(baf_defer_node_ty_, cur_node, 2, "defer.env_ptr");
    llvm::Value* env = builder_.CreateLoad(ptr_ty_, env_ptr, "defer.env");
    auto* thunk_fty = llvm::FunctionType::get(void_ty_, {ptr_ty_}, false);
    builder_.CreateCall(thunk_fty, thunk, {env});

    llvm::Value* cur_after = builder_.CreateLoad(ptr_ty_, fctx.defer_head_ptr, "defer.cur_after");
    llvm::Value* next_ptr = builder_.CreateStructGEP(baf_defer_node_ty_, cur_after, 0, "defer.next_ptr");
    llvm::Value* next_node = builder_.CreateLoad(ptr_ty_, next_ptr, "defer.next");
    builder_.CreateStore(next_node, fctx.defer_head_ptr);
    builder_.CreateBr(loop_bb);

    builder_.SetInsertPoint(done_bb);
    if (fctx.return_type == nullptr || fctx.return_type->is_void()) {
        emit_pop_frame_if_needed(fctx);
        builder_.CreateRetVoid();
    } else {
        llvm::Value* ret_val = builder_.CreateLoad(
            to_llvm_type(fctx.return_type), get_var_addr(*fctx.ret_storage), "defer.ret_val");
        emit_pop_frame_if_needed(fctx);
        builder_.CreateRet(ret_val);
    }
}

void CodegenImpl::emit_delayed_call(const Expr& expr, FuncCtx& fctx) {
    const auto& call = std::get<CallExpr>(expr.node);
    const ResolvedCall& rc = sema_.calls.at(&call);
    const CallReceiver receiver = call_receiver(call, rc);
    const Type* tuple_type = nullptr;
    if (call.args.size() == 1) {
        const Type* type = sema_.expr_types.at(call.args[0].get());
        if (type->is_tuple()) {
            tuple_type = type;
        }
    }

    std::vector<const Type*> field_types;
    if (receiver.type != nullptr) {
        field_types.push_back(receiver.type);
    }
    if (tuple_type != nullptr) {
        const auto& params = call_params(rc, receiver);
        field_types.insert(field_types.end(), params.begin(), params.end());
    } else {
        for (const auto& arg : call.args) {
            auto coercion = sema_.iface_coercions.find(arg.get());
            field_types.push_back(coercion != sema_.iface_coercions.end()
                                      ? coercion->second : sema_.expr_types.at(arg.get()));
        }
    }

    // A panic or a call to a tracked function reports where the defer was written. In a tracked
    // function that is its caller's location, which only exists at run time, so the environment keeps it.
    const bool needs_location = rc.kind == ResolvedCall::Kind::BuiltinPanic ||
                                ((rc.kind == ResolvedCall::Kind::DirectFunc || rc.kind == ResolvedCall::Kind::Method) &&
                                 rc.func != nullptr && sema_.func_sigs.at(rc.func).track_caller);
    llvm::Value* location = needs_location ? call_location(fctx, expr.span) : nullptr;
    const bool captures_location = location != nullptr && !llvm::isa<llvm::Constant>(location);

    const uint64_t id = delayed_call_counter_++;
    const char* name = "defer";
    llvm::Value* null_ptr = llvm::ConstantPointerNull::get(ptr_ty_);
    llvm::Value* env = null_ptr;
    llvm::StructType* env_type = nullptr;
    if (!field_types.empty() || captures_location) {
        std::vector<llvm::Type*> llvm_fields;
        for (const Type* type : field_types) {
            llvm_fields.push_back(to_llvm_type(type));
        }
        if (captures_location) {
            // Locations are constants outside the heap, so the collector need not trace this field.
            llvm_fields.push_back(ptr_ty_);
        }
        env_type = llvm::StructType::get(*ctx_, llvm_fields);
        const llvm::StructLayout* layout = mod_->getDataLayout().getStructLayout(env_type);
        std::vector<uint64_t> offsets;
        for (size_t i = 0; i < field_types.size(); ++i) {
            collect_ptr_offsets(field_types[i], layout->getElementOffset(i), offsets);
        }
        const uint64_t size = layout->getSizeInBytes();
        llvm::Constant* desc = create_type_desc_from_offsets(std::format("{}Env_{}", name, id), size, offsets);
        report_heap_escape(diag_.file(), expr.span, "deferred call environment", "retained until defer runs");
        env = emit_gc_alloc_size(fctx, size, desc, "call.env");
        builder_.CreateStore(env, fctx.call_env_root);

        // Store each value before evaluating the next, which may collect.
        unsigned field = 0;
        auto capture = [&](llvm::Value* value) {
            builder_.CreateStore(value, builder_.CreateStructGEP(env_type, env, field++));
        };
        if (receiver.type != nullptr) {
            capture(emit_call_receiver(receiver, rc, fctx));
        }
        if (tuple_type != nullptr) {
            llvm::Value* tuple = emit_expr(call.args[0].get(), fctx);
            const auto& params = call_params(rc, receiver);
            for (size_t i = 0; i < params.size(); ++i) {
                llvm::Value* value = builder_.CreateExtractValue(tuple, i);
                if (params[i]->is_interface() && tuple_type->tuple_elems[i] != params[i]) {
                    value = emit_box_interface(value, tuple_type->tuple_elems[i], params[i], fctx, call.args[0]->span);
                }
                capture(value);
            }
        } else {
            for (const auto& arg : call.args) {
                capture(emit_expr(arg.get(), fctx));
            }
        }
        if (captures_location) {
            capture(location);
        }
    }

    auto* thunk_type = llvm::FunctionType::get(void_ty_, {ptr_ty_}, false);
    auto* thunk = llvm::Function::Create(
        thunk_type, llvm::Function::InternalLinkage,
        std::format("__baf_{}_thunk_{}", name, id), *mod_);
    {
        llvm::IRBuilderBase::InsertPointGuard guard(builder_);
        builder_.SetInsertPoint(llvm::BasicBlock::Create(*ctx_, "entry", thunk));
        llvm::Value* env_arg = &*thunk->arg_begin();
        CallInputs inputs;
        if (captures_location) {
            inputs.location = builder_.CreateLoad(
                ptr_ty_, builder_.CreateStructGEP(env_type, env_arg, field_types.size()), "defer.loc");
        } else {
            inputs.location = location;
        }
        for (size_t i = 0; i < field_types.size(); ++i) {
            llvm::Value* ptr = builder_.CreateStructGEP(env_type, env_arg, i);
            llvm::Value* value = builder_.CreateLoad(to_llvm_type(field_types[i]), ptr);
            if (i == 0 && receiver.type != nullptr) {
                inputs.receiver = value;
            } else {
                inputs.args.push_back(value);
            }
        }
        FuncCtx thunk_ctx;
        thunk_ctx.fn = thunk;
        thunk_ctx.loc_function = fctx.loc_function;
        thunk_ctx.cur_span = expr.span;
        emit_call(call, &expr, thunk_ctx, &inputs);
        if (!builder_.GetInsertBlock()->hasTerminator()) {
            builder_.CreateRetVoid();
        }
    }

    llvm::Constant* desc = get_defer_node_desc();
    const uint64_t size = mod_->getDataLayout().getTypeAllocSize(baf_defer_node_ty_);
    llvm::Value* node = emit_gc_alloc_size(fctx, size, desc, "defer.node");
    llvm::Value* defer_head = fctx.iter_defer_head_ptr != nullptr ? fctx.iter_defer_head_ptr : fctx.defer_head_ptr;
    llvm::Value* previous = builder_.CreateLoad(ptr_ty_, defer_head, "defer.old_head");
    builder_.CreateStore(previous, builder_.CreateStructGEP(baf_defer_node_ty_, node, 0));
    builder_.CreateStore(thunk, builder_.CreateStructGEP(baf_defer_node_ty_, node, 1));
    builder_.CreateStore(env, builder_.CreateStructGEP(baf_defer_node_ty_, node, 2));
    builder_.CreateStore(node, defer_head);
    if (env_type != nullptr) {
        builder_.CreateStore(null_ptr, fctx.call_env_root);
    }
    clear_temp_roots(fctx);
}

} // namespace baf_lang::codegen_detail
