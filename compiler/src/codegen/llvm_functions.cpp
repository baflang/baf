#include "codegen/llvm_codegen_internal.hpp"

#include <algorithm>
#include <format>

namespace baf_lang::codegen_detail {

void CodegenImpl::emit_function(size_t pkg_id, const FuncDecl& fn) {
    llvm::Function* lfn = get_llvm_func(&fn);
    const FuncSig& sig = sema_.func_sigs.at(&fn);
    DiagnosticEngine::FileScope file_scope(diag_, sig.source_file);

    FuncCtx fctx;
    fctx.pkg_id = pkg_id;
    fctx.fn = lfn;
    fctx.decl = &fn;
    fctx.return_type = sig.return_type;
    fctx.loc_function = location_function_name(&fn);
    fctx.cur_span = fn.span;
    fctx.end_loc = fn.span.end;

    if (may_gc_funcs_.contains(&fn)) {
        if (fn.receiver.has_value() && sig.receiver_type != nullptr) {
            fctx.var_root_count += count_var_roots(&fn.receiver.value(), sig.receiver_type);
        }
        for (size_t i = 0; i < fn.params.size(); ++i) {
            if (sig.params[i] != nullptr) {
                fctx.var_root_count += count_var_roots(&fn.params[i], sig.params[i]);
            }
        }
        if (fn.body) {
            for (const auto& s : fn.body->stmts) {
                prescan_stmt(s.get(), fctx);
            }
        }
        if (fctx.has_defers) {
            fctx.var_root_count += 1; // defer_head slot
            if (sig.return_type != nullptr && !sig.return_type->is_void()) {
                fctx.var_root_count += count_var_roots(nullptr, sig.return_type);
            }
        }
        fctx.root_count = fctx.var_root_count + fctx.temp_root_count;
    }

    auto* entry_bb = llvm::BasicBlock::Create(*ctx_, "entry", lfn);
    builder_.SetInsertPoint(entry_bb);
    begin_debug_function(fctx, lfn, sig.source_file, fctx.loc_function, fn.span.start, &sig);

    setup_gc_frame_and_defers(fctx, false);

    fctx.scopes.emplace_back();
    auto arg_it = lfn->arg_begin();
    unsigned arg_no = 0;
    if (fn.receiver.has_value() && sig.receiver_type != nullptr) {
        arg_it->setName(fn.receiver->name);
        VarStorage vs = alloc_local_var(fctx, fn.receiver->name, sig.receiver_type,
                                        &fn.receiver.value(), fn.receiver->span, ++arg_no);
        builder_.CreateStore(&*arg_it, get_var_addr(vs));
        sync_struct_roots(fctx, vs);
        fctx.scopes.back().emplace(fn.receiver->name, vs);
        ++arg_it;
    }
    for (size_t i = 0; i < fn.params.size(); ++i, ++arg_it) {
        const auto& p = fn.params[i];
        const Type* pty = sig.params[i];
        arg_it->setName(p.name);
        VarStorage vs = alloc_local_var(fctx, p.name, pty, &p, p.span, ++arg_no);
        builder_.CreateStore(&*arg_it, get_var_addr(vs));
        sync_struct_roots(fctx, vs);
        fctx.scopes.back().emplace(p.name, vs);
    }
    if (sig.track_caller) {
        arg_it->setName("caller.loc");
        fctx.caller_loc = &*arg_it;
    }

    if (fn.body) {
        for (const auto& s : fn.body->stmts) {
            if (builder_.GetInsertBlock()->hasTerminator()) {
                break;
            }
            emit_stmt(*s, fctx);
        }
    }

    if (!builder_.GetInsertBlock()->hasTerminator()) {
        if (fctx.has_defers) {
            if (sig.return_type != nullptr && !sig.return_type->is_void()) {
                builder_.CreateStore(llvm::Constant::getNullValue(to_llvm_type(sig.return_type)),
                                     get_var_addr(*fctx.ret_storage));
                sync_struct_roots(fctx, *fctx.ret_storage);
            }
            builder_.CreateBr(fctx.defer_exit_bb);
        } else {
            emit_pop_frame_if_needed(fctx);
            if (sig.return_type->is_void()) {
                builder_.CreateRetVoid();
            } else {
                builder_.CreateRet(llvm::Constant::getNullValue(to_llvm_type(sig.return_type)));
            }
        }
    }
    emit_defer_exit_block(fctx);
    builder_.SetCurrentDebugLocation({});
}

void CodegenImpl::emit_start_asm() {
    if (mod_->getTargetTriple().getArch() == llvm::Triple::aarch64) {
        mod_->appendModuleInlineAsm(llvm::StringRef(
            ".text\n"
            ".globl _start\n"
            ".type _start, %function\n"
            "_start:\n"
            "    mov x29, xzr\n"
            "    mov x0, sp\n"
            "    bl __baf_entry\n"
            "    brk #0\n"));
        return;
    }
    mod_->appendModuleInlineAsm(llvm::StringRef(
        ".text\n"
        ".globl _start\n"
        ".type _start, @function\n"
        "_start:\n"
        // Point the thread pointer at a block whose stack limit (%fs:112) is
        // 0, before the first function's split-stack check reads it.
        "    mov $158, %eax\n" // arch_prctl
        "    mov $0x1002, %edi\n" // ARCH_SET_FS
        "    lea baf_boot_tls(%rip), %rsi\n"
        "    syscall\n"
        "    xor %rbp, %rbp\n"
        "    mov %rsp, %rdi\n"
        "    and $-16, %rsp\n"
        "    call __baf_entry\n"
        "    ud2\n"));
}

void CodegenImpl::emit_runtime_init(llvm::Value* init_sp) {
    builder_.CreateCall(rt_init_);
    builder_.CreateCall(os_init_args_, {init_sp});
    // After the environment is known, which may override these.
    builder_.CreateCall(gc_configure_, {llvm::ConstantInt::get(i64_ty_, gc_settings_.goal_percent),
                                        llvm::ConstantInt::get(i64_ty_, gc_settings_.memory_limit)});
    auto* fn = llvm::Function::Create(llvm::FunctionType::get(void_ty_, false), llvm::Function::InternalLinkage,
                                      "__baf_static_init", *mod_);
    static_init_ = llvm::BasicBlock::Create(*ctx_, "entry", fn);
    llvm::ReturnInst::Create(*ctx_, static_init_);
    builder_.CreateCall(fn);
}

void CodegenImpl::emit_static_roots() {
    if (static_init_ == nullptr) return;
    // Filling the maps can already collect.
    llvm::IRBuilderBase::InsertPointGuard guard(builder_);
    builder_.SetInsertPoint(static_init_, static_init_->getFirstInsertionPt());
    std::vector<llvm::Constant*> roots;
    const auto add_roots = [&](const Type* type, llvm::GlobalVariable* global) {
        std::vector<uint64_t> offsets;
        collect_ptr_offsets(type, 0, offsets);
        for (uint64_t offset : offsets) {
            roots.push_back(llvm::ConstantExpr::getGetElementPtr(
                i8_ty_, global, llvm::ConstantInt::get(i64_ty_, offset)));
        }
    };
    for (const auto& object : sema_.static_objects) {
        // Only the attributes that the program uses are emitted. What a boxed value refers to is
        // never freed, since it was made at compile time too.
        const auto emitted = static_objects_.find(object.get());
        if (emitted == static_objects_.end() || object->kind == StaticObject::Kind::Boxed) continue;
        const Type* type = object->init.type;
        if (object->kind == StaticObject::Kind::Map) {
            type = sema_.func_sigs.at(sema_.map_funcs.at(type).init).params[0]->elem;
        }
        add_roots(type, emitted->second);
    }
    for (const auto& [pkg, globals] : globals_) {
        for (const auto& [name, storage] : globals) {
            auto* global = llvm::cast<llvm::GlobalVariable>(storage.ptr);
            if (global->isConstant()) {
                continue;
            }
            add_roots(storage.type, global);
        }
    }
    if (!sema_.uses_spawn && roots.empty()) return;
    llvm::Constant* table = llvm::ConstantPointerNull::get(ptr_ty_);
    if (!roots.empty()) {
        auto* type = llvm::ArrayType::get(ptr_ty_, roots.size());
        table = new llvm::GlobalVariable(*mod_, type, true, llvm::GlobalValue::PrivateLinkage,
                                         llvm::ConstantArray::get(type, roots), "__baf_global_roots");
    }
    llvm::FunctionCallee init = sema_.uses_spawn ? task_init_ : gc_register_globals_;
    builder_.CreateCall(init, {table, llvm::ConstantInt::get(i64_ty_, roots.size())});
}

void CodegenImpl::emit_start_wrapper() {
    auto* entry_fty = llvm::FunctionType::get(void_ty_, {ptr_ty_}, false);
    auto* entry_fn = llvm::Function::Create(entry_fty, llvm::Function::ExternalLinkage, "__baf_entry", *mod_);
    auto* bb = llvm::BasicBlock::Create(*ctx_, "entry", entry_fn);
    builder_.SetInsertPoint(bb);
    emit_runtime_init(&*entry_fn->arg_begin());

    llvm::Value* exit_code = llvm::ConstantInt::get(i64_ty_, 0);
    switch (entry_mode_) {
        case EntryMode::Main: exit_code = emit_main(entry_fn); break;
        case EntryMode::Test: exit_code = emit_tests(); break;
        case EntryMode::Benchmark: emit_benchmarks(); break;
    }
    builder_.CreateCall(rt_shutdown_, {});
    builder_.CreateCall(rt_exit_, {exit_code});
    builder_.CreateUnreachable();
    if (sema_.libraries.empty()) {
        emit_start_asm();
    } else {
        emit_c_main();
    }
}

// The C library's startup code calls main, with an argv that still points into
// the initial stack: the argument count is in the word before it.
void CodegenImpl::emit_c_main() {
    auto* type = llvm::FunctionType::get(i32_ty_, {i32_ty_, ptr_ty_}, false);
    auto* fn = llvm::Function::Create(type, llvm::Function::ExternalLinkage, "main", *mod_);
    builder_.SetInsertPoint(llvm::BasicBlock::Create(*ctx_, "entry", fn));
    llvm::Value* init_sp = builder_.CreateConstGEP1_64(i64_ty_, fn->getArg(1), static_cast<uint64_t>(-1), "init.sp");
    builder_.CreateCall(mod_->getFunction("__baf_entry"), {init_sp});
    builder_.CreateUnreachable();
}

llvm::Value* CodegenImpl::emit_main(llvm::Function* entry_fn) {
    const bool returns_error = sema_.func_sigs.at(sema_.entry_main).return_type == sema_.types.error_t();
    FuncCtx fctx;
    fctx.fn = entry_fn;
    fctx.root_count = returns_error ? 1 : 0;
    setup_gc_frame_and_defers(fctx, false);

    std::vector<llvm::Value*> main_args;
    append_location_arg(sema_.entry_main, main_args, nullptr);
    llvm::Value* result = builder_.CreateCall(get_llvm_func(sema_.entry_main), main_args);
    llvm::Value* exit_code = llvm::ConstantInt::get(i64_ty_, 0);
    if (returns_error) {
        llvm::Value* itab = builder_.CreateExtractValue(result, 0, "main.error.itab");
        llvm::Value* failed = builder_.CreateIsNotNull(itab, "main.failed");
        auto* report_bb = llvm::BasicBlock::Create(*ctx_, "main.report_error", entry_fn);
        auto* finish_bb = llvm::BasicBlock::Create(*ctx_, "main.finish", entry_fn);
        builder_.CreateCondBr(failed, report_bb, finish_bb);

        builder_.SetInsertPoint(report_bb);
        llvm::Value* data = builder_.CreateExtractValue(result, 1, "main.error.data");
        llvm::Value* root_slot = get_root_slot_ptr(fctx, 0);
        builder_.CreateStore(data, root_slot);
        llvm::Value* message = emit_error_message(itab, data);
        llvm::Value* message_data = builder_.CreateExtractValue(message, 0, "main.message.data");
        llvm::Value* message_len = builder_.CreateExtractValue(message, 1, "main.message.len");
        if (sema_.uses_spawn) {
            // Another task can collect while this task is blocked writing to stderr.
            builder_.CreateStore(message_data, root_slot);
            builder_.CreateCall(task_block_begin_);
        }
        auto* stderr_fd = llvm::ConstantInt::get(i64_ty_, 2);
        auto* newline = create_global_string("\n", "__baf_main_error_newline");
        builder_.CreateCall(sys_write_, {stderr_fd, message_data, message_len});
        builder_.CreateCall(sys_write_, {stderr_fd, newline, llvm::ConstantInt::get(i64_ty_, 1)});
        if (sema_.uses_spawn) {
            builder_.CreateCall(task_block_end_);
        }
        builder_.CreateBr(finish_bb);

        builder_.SetInsertPoint(finish_bb);
        exit_code = builder_.CreateZExt(failed, i64_ty_, "main.exit_code");
    }
    emit_pop_frame_if_needed(fctx);
    if (sema_.uses_spawn) {
        builder_.CreateCall(task_drain_);
    }
    return exit_code;
}

llvm::Value* CodegenImpl::emit_tests() {
    builder_.CreateCall(rt_test_begin_, {llvm::ConstantInt::getSigned(i64_ty_, test_results_fd_)});

    // Allocate a 1-slot GC frame in test main so testing.T survives GC inside tests
    auto* arr_ty = llvm::ArrayType::get(ptr_ty_, 1);
    auto* frame_ty = llvm::StructType::get(*ctx_, {ptr_ty_, i64_ty_, arr_ty});
    llvm::AllocaInst* frame = builder_.CreateAlloca(frame_ty, nullptr, "test.gc.frame");
    builder_.CreateStore(llvm::ConstantPointerNull::get(ptr_ty_), builder_.CreateStructGEP(frame_ty, frame, 0));
    builder_.CreateStore(llvm::ConstantInt::get(i64_ty_, 1), builder_.CreateStructGEP(frame_ty, frame, 1));
    builder_.CreateStore(llvm::Constant::getNullValue(arr_ty), builder_.CreateStructGEP(frame_ty, frame, 2));
    builder_.CreateCall(gc_push_frame_, {frame});
    llvm::Value* t_slot = builder_.CreateConstInBoundsGEP2_64(
        arr_ty, builder_.CreateStructGEP(frame_ty, frame, 2), 0, 0);

    for (const auto& tf : sema_.test_funcs) {
        const auto label = std::string_view(tf.func->name).substr(std::string_view("test_").size());
        llvm::Constant* name_str = create_global_string(label, "__baf_testname_" + tf.func->name);

        llvm::Function* test_fn = get_llvm_func(tf.func);
        if (tf.takes_t) {
            const FuncSig& sig = sema_.func_sigs.at(tf.func);
            const Type* t_struct_ty = sig.params[0]->elem;
            llvm::Constant* t_desc = get_or_create_type_desc(t_struct_ty);
            llvm::Value* t_ptr = builder_.CreateCall(gc_alloc_, {t_desc}, "testing.T");
            builder_.CreateStore(t_ptr, t_slot);
            std::vector<llvm::Value*> test_args{t_ptr};
            append_location_arg(tf.func, test_args, nullptr);
            builder_.CreateCall(test_fn, test_args);
            if (sema_.uses_spawn) {
                builder_.CreateCall(task_drain_);
            }
            llvm::Value* failed_ptr = builder_.CreateStructGEP(
                struct_llvm_types_.at(t_struct_ty), t_ptr, 0);
            llvm::Value* failed_val = builder_.CreateLoad(bool_ty_, failed_ptr);
            builder_.CreateStore(llvm::ConstantPointerNull::get(ptr_ty_), t_slot);
            builder_.CreateCall(rt_test_end_, {name_str, failed_val});
        } else {
            std::vector<llvm::Value*> test_args;
            append_location_arg(tf.func, test_args, nullptr);
            builder_.CreateCall(test_fn, test_args);
            if (sema_.uses_spawn) {
                builder_.CreateCall(task_drain_);
            }
            builder_.CreateCall(rt_test_end_, {name_str, llvm::ConstantInt::get(bool_ty_, 0)});
        }
    }

    builder_.CreateCall(gc_pop_frame_, {frame});
    llvm::Value* rc = builder_.CreateCall(rt_test_summary_, {});
    return builder_.CreateSExt(rc, i64_ty_);
}

void CodegenImpl::emit_benchmarks() {
    if (sema_.benchmark_funcs.empty()) {
        constexpr std::string_view message = "No benchmarks found\n";
        auto* data = create_global_string(message, "__baf_no_benchmarks");
        builder_.CreateCall(sys_write_, {llvm::ConstantInt::get(i64_ty_, 1), data,
                                        llvm::ConstantInt::get(i64_ty_, message.size())});
        return;
    }

    constexpr std::string_view prefix = "bench_";
    size_t name_width = 0;
    for (const auto* fn : sema_.benchmark_funcs) {
        name_width = std::max(name_width, fn->name.size() - prefix.size());
    }

    auto* runner = get_llvm_func(sema_.benchmark_runner);
    for (const auto* fn : sema_.benchmark_funcs) {
        auto label = fn->name.substr(prefix.size());
        label.resize(name_width, ' ');
        auto* name = llvm::ConstantStruct::get(
            baf_string_ty_, {create_global_string(label, "__baf_benchname_" + fn->name),
                             llvm::ConstantInt::get(i64_ty_, label.size())});
        auto* callback = llvm::ConstantStruct::get(
            baf_closure_ty_, {get_or_create_fn_wrapper(fn), llvm::ConstantPointerNull::get(ptr_ty_)});
        builder_.CreateCall(runner, {name, callback});
    }
}

llvm::Value* CodegenImpl::emit_bound_method(const FieldExpr& fe, const BoundMethodInfo& bm,
                                            const Expr* expr, FuncCtx& fctx) {
    const FuncSig& sig = sema_.func_sigs.at(bm.func);
    const Type* recv_ty = sig.receiver_type;
    llvm::Value* recv_val = nullptr;
    if (bm.auto_addr) {
        recv_val = emit_lvalue(fe.base.get(), fctx);
    } else if (bm.auto_deref) {
        llvm::Value* ptr = emit_expr(fe.base.get(), fctx);
        recv_val = builder_.CreateLoad(to_llvm_type(recv_ty), ptr);
    } else {
        recv_val = emit_expr(fe.base.get(), fctx);
    }

    llvm::Function* target = get_llvm_func(bm.func);
    // A tracked method gets a thunk for each place it becomes a value, which passes that place on.
    llvm::Constant* loc = sig.track_caller ? site_location(fctx, expr->span) : nullptr;
    const auto thunk_key = std::make_pair(bm.func, loc);
    llvm::Function* thunk = nullptr;
    if (auto it = bound_method_thunks_.find(thunk_key); it != bound_method_thunks_.end()) {
        thunk = it->second;
    } else {
        std::vector<llvm::Type*> param_tys{ptr_ty_};
        for (const Type* p : sig.params) {
            param_tys.push_back(to_llvm_type(p));
        }
        auto* thunk_fty = llvm::FunctionType::get(to_llvm_type(sig.return_type), param_tys, false);
        thunk = llvm::Function::Create(
            thunk_fty, llvm::Function::InternalLinkage,
            std::format("__baf_bm_{}_{}", target->getName().str(), wrapper_counter_++), *mod_);
        llvm::IRBuilderBase::InsertPointGuard guard(builder_);
        auto* bb = llvm::BasicBlock::Create(*ctx_, "entry", thunk);
        builder_.SetInsertPoint(bb);
        auto ait = thunk->arg_begin();
        llvm::Value* env_arg = &*ait++;
        llvm::Value* loaded_recv = builder_.CreateLoad(to_llvm_type(recv_ty), env_arg, "bm.recv");
        std::vector<llvm::Value*> fwd_args{loaded_recv};
        for (; ait != thunk->arg_end(); ++ait) {
            fwd_args.push_back(&*ait);
        }
        append_location_arg(bm.func, fwd_args, loc);
        llvm::Value* res = builder_.CreateCall(target, fwd_args);
        if (sig.return_type->is_void()) {
            builder_.CreateRetVoid();
        } else {
            builder_.CreateRet(res);
        }
        bound_method_thunks_.emplace(thunk_key, thunk);
    }

    llvm::Constant* recv_desc = get_or_create_type_desc(recv_ty);
    report_heap_escape(diag_.file(), expr->span, "bound method receiver", "stored in method value");
    llvm::Value* env_ptr = emit_gc_alloc_inline(fctx, recv_ty, recv_desc, "bm.env");
    builder_.CreateStore(recv_val, env_ptr);

    llvm::Value* clos = llvm::UndefValue::get(baf_closure_ty_);
    clos = builder_.CreateInsertValue(clos, thunk, 0);
    clos = builder_.CreateInsertValue(clos, env_ptr, 1);
    record_temp_root(fctx, expr, sema_.expr_types.at(expr), clos);
    return clos;
}

llvm::Value* CodegenImpl::emit_func_lit(const FuncLitExpr& lit, const Expr* expr, FuncCtx& fctx) {
    const auto& captures = sema_.closure_captures.at(&lit);
    const Type* fn_ty = sema_.closure_types.at(&lit);
    bool has_env = !captures.empty();
    bool param_escaped = false;
    for (const auto& p : lit.params) {
        if (sema_.escaped_vars.contains(&p)) {
            param_escaped = true;
            break;
        }
    }
    bool needs_gc = has_env || param_escaped ||
                    (lit.body && block_may_gc(*lit.body)) ||
                    (lit.body_expr && expr_may_gc(*lit.body_expr));

    std::vector<llvm::Type*> param_tys{ptr_ty_};
    for (const Type* p : fn_ty->func_params) {
        param_tys.push_back(to_llvm_type(p));
    }
    auto* clos_fty = llvm::FunctionType::get(to_llvm_type(fn_ty->func_return), param_tys, false);
    uint64_t cid = closure_counter_++;
    auto* clos_fn = llvm::Function::Create(
        clos_fty, llvm::Function::InternalLinkage,
        std::format("__baf_closure_{}", cid), *mod_);

    {
        llvm::IRBuilderBase::InsertPointGuard guard(builder_);
        FuncCtx child_fctx;
        child_fctx.pkg_id = fctx.pkg_id;
        child_fctx.fn = clos_fn;
        child_fctx.return_type = fn_ty->func_return;
        child_fctx.loc_function = fctx.loc_function;
        child_fctx.cur_span = expr->span;
        child_fctx.end_loc = expr->span.end;

        if (needs_gc) {
            if (has_env) {
                child_fctx.var_root_count += 1; // %env slot
            }
            for (size_t i = 0; i < lit.params.size(); ++i) {
                if (fn_ty->func_params[i] != nullptr) {
                    child_fctx.var_root_count += count_var_roots(&lit.params[i], fn_ty->func_params[i]);
                }
            }
            if (lit.body) {
                for (const auto& s : lit.body->stmts) {
                    prescan_stmt(s.get(), child_fctx);
                }
            } else if (lit.body_expr) {
                count_roots_in_expr(lit.body_expr.get(), child_fctx, true);
            }
            if (child_fctx.has_defers) {
                child_fctx.var_root_count += 1;
                if (!fn_ty->func_return->is_void()) {
                    child_fctx.var_root_count += count_var_roots(nullptr, fn_ty->func_return);
                }
            }
            child_fctx.root_count = child_fctx.var_root_count + child_fctx.temp_root_count;
        }

        auto* entry_bb = llvm::BasicBlock::Create(*ctx_, "entry", clos_fn);
        builder_.SetInsertPoint(entry_bb);
        builder_.SetCurrentDebugLocation({});
        if (fctx.di_scope != nullptr) {
            begin_debug_function(child_fctx, clos_fn, diag_.file(),
                                 std::format("{}.func{}", fctx.loc_function, ++fctx.closure_count),
                                 expr->span.start, nullptr);
        }
        setup_gc_frame_and_defers(child_fctx, has_env);

        child_fctx.scopes.emplace_back();
        auto arg_it = clos_fn->arg_begin();
        llvm::Value* env_arg = &*arg_it++;
        env_arg->setName("env");

        llvm::StructType* env_st = nullptr;
        if (has_env) {
            env_st = llvm::StructType::get(*ctx_, std::vector<llvm::Type*>(captures.size(), ptr_ty_), false);
            for (size_t i = 0; i < captures.size(); ++i) {
                llvm::Value* cap_slot = builder_.CreateStructGEP(
                    env_st, env_arg, static_cast<unsigned>(i), "cap." + captures[i].name);
                declare_debug_capture(child_fctx, captures[i].name, captures[i].type, static_cast<unsigned>(i),
                                      expr->span);
                VarStorage cvs{captures[i].type, cap_slot, false, false, 0, 0, true};
                child_fctx.scopes.back().emplace(captures[i].name, cvs);
                child_fctx.decl_storage[captures[i].decl_node] = cvs;
            }
        }

        for (size_t i = 0; i < lit.params.size(); ++i, ++arg_it) {
            const auto& p = lit.params[i];
            const Type* pty = fn_ty->func_params[i];
            arg_it->setName(p.name);
            VarStorage vs = alloc_local_var(child_fctx, p.name, pty, &p, p.span, static_cast<unsigned>(i + 1));
            builder_.CreateStore(&*arg_it, get_var_addr(vs));
            sync_struct_roots(child_fctx, vs);
            child_fctx.scopes.back().emplace(p.name, vs);
        }

        if (lit.body) {
            for (const auto& s : lit.body->stmts) {
                if (builder_.GetInsertBlock()->hasTerminator()) {
                    break;
                }
                emit_stmt(*s, child_fctx);
            }
        } else if (lit.body_expr) {
            llvm::Value* rv = emit_expr(lit.body_expr.get(), child_fctx);
            if (!builder_.GetInsertBlock()->hasTerminator()) {
                emit_pop_frame_if_needed(child_fctx);
                if (fn_ty->func_return->is_void()) {
                    builder_.CreateRetVoid();
                } else {
                    builder_.CreateRet(rv);
                }
            }
        }

        if (!builder_.GetInsertBlock()->hasTerminator()) {
            if (child_fctx.has_defers) {
                if (!fn_ty->func_return->is_void()) {
                    builder_.CreateStore(
                        llvm::Constant::getNullValue(to_llvm_type(fn_ty->func_return)),
                        get_var_addr(*child_fctx.ret_storage));
                    sync_struct_roots(child_fctx, *child_fctx.ret_storage);
                }
                builder_.CreateBr(child_fctx.defer_exit_bb);
            } else {
                emit_pop_frame_if_needed(child_fctx);
                if (fn_ty->func_return->is_void()) {
                    builder_.CreateRetVoid();
                } else {
                    builder_.CreateRet(llvm::Constant::getNullValue(to_llvm_type(fn_ty->func_return)));
                }
            }
        }
        emit_defer_exit_block(child_fctx);
    }

    if (!has_env) {
        return llvm::ConstantStruct::get(
            baf_closure_ty_, {clos_fn, llvm::ConstantPointerNull::get(ptr_ty_)});
    }

    auto* env_st = llvm::StructType::get(*ctx_, std::vector<llvm::Type*>(captures.size(), ptr_ty_), false);
    const llvm::StructLayout* env_layout = mod_->getDataLayout().getStructLayout(env_st);
    std::vector<uint64_t> offsets;
    offsets.reserve(captures.size());
    for (size_t i = 0; i < captures.size(); ++i) {
        offsets.push_back(env_layout->getElementOffset(static_cast<unsigned>(i)));
    }
    uint64_t env_sz = mod_->getDataLayout().getTypeAllocSize(env_st);
    llvm::Constant* env_desc = create_type_desc_from_offsets(
        std::format("ClosEnv_{}", cid), env_sz, offsets);
    report_heap_escape(diag_.file(), expr->span, "closure environment", "captures local variables");
    llvm::Value* env_ptr = emit_gc_alloc_size(fctx, env_sz, env_desc, "clos.env");
    for (size_t i = 0; i < captures.size(); ++i) {
        const VarStorage& outer_vs = fctx.decl_storage.at(captures[i].decl_node);
        llvm::Value* box_ptr = builder_.CreateLoad(ptr_ty_, outer_vs.ptr, "cap.box");
        llvm::Value* dst = builder_.CreateStructGEP(env_st, env_ptr, static_cast<unsigned>(i));
        builder_.CreateStore(box_ptr, dst);
    }

    llvm::Value* clos = llvm::UndefValue::get(baf_closure_ty_);
    clos = builder_.CreateInsertValue(clos, clos_fn, 0);
    clos = builder_.CreateInsertValue(clos, env_ptr, 1);
    record_temp_root(fctx, expr, fn_ty, clos);
    return clos;
}

} // namespace baf_lang::codegen_detail
