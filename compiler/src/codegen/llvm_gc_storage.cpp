#include "baf_size_classes.hpp"
#include "codegen/llvm_codegen_internal.hpp"

namespace baf_lang::codegen_detail {

llvm::Value* CodegenImpl::get_root_slot_ptr(FuncCtx& fctx, uint64_t slot) {
    if (profile_ == BuildProfile::Optimized) {
        return gc_frames_.at(fctx.fn).slots.at(slot);
    }
    llvm::Value* roots_arr = builder_.CreateStructGEP(
        fctx.gc_frame->getAllocatedType(), fctx.gc_frame, 2, "gc.roots");
    return builder_.CreateConstInBoundsGEP2_64(fctx.roots_arr_ty, roots_arr, 0, slot, "gc.slot");
}

void CodegenImpl::store_temp_roots_rec(FuncCtx& fctx, llvm::Value* val, const Type* ty, uint64_t& slot) {
    if (!ty) return;
    if (ty->is_pointer() || ty->is_map()) {
        builder_.CreateStore(val, get_root_slot_ptr(fctx, slot++));
        return;
    }
    if (ty->is_slice() || ty->is_string()) {
        llvm::Value* p = builder_.CreateExtractValue(val, 0, "str_or_slice.root");
        builder_.CreateStore(p, get_root_slot_ptr(fctx, slot++));
        return;
    }
    if (ty->is_func() || ty->is_interface() || ty->is_any()) {
        llvm::Value* p = builder_.CreateExtractValue(val, 1, "fn_or_iface.root");
        builder_.CreateStore(p, get_root_slot_ptr(fctx, slot++));
        return;
    }
    if (ty->is_array()) {
        if (count_gc_ptrs_in_type(ty->elem) == 0) return;
        for (uint64_t i = 0; i < ty->array_len; ++i) {
            llvm::Value* ev = builder_.CreateExtractValue(val, static_cast<unsigned>(i));
            store_temp_roots_rec(fctx, ev, ty->elem, slot);
        }
        return;
    }
    if (ty->is_tuple()) {
        for (size_t i = 0; i < ty->tuple_elems.size(); ++i) {
            if (count_gc_ptrs_in_type(ty->tuple_elems[i]) > 0) {
                llvm::Value* ev = builder_.CreateExtractValue(val, static_cast<unsigned>(i));
                store_temp_roots_rec(fctx, ev, ty->tuple_elems[i], slot);
            }
        }
        return;
    }
    if (ty->is_struct()) {
        const auto& fields = ty->struct_info->fields;
        for (size_t i = 0; i < fields.size(); ++i) {
            if (count_gc_ptrs_in_type(fields[i].type) > 0) {
                llvm::Value* fv = builder_.CreateExtractValue(val, static_cast<unsigned>(i));
                store_temp_roots_rec(fctx, fv, fields[i].type, slot);
            }
        }
    }
}

void CodegenImpl::record_temp_root(FuncCtx& fctx, const Expr* e, const Type* ty, llvm::Value* val) {
    if (!e || !ty) return;
    auto slot_it = fctx.temp_root_slots.find(e);
    if (slot_it == fctx.temp_root_slots.end()) return;
    uint64_t slot = fctx.var_root_count + slot_it->second.base;
    uint64_t start_slot = slot;
    store_temp_roots_rec(fctx, val, ty, slot);
    for (uint64_t s = start_slot; s < slot; ++s) {
        fctx.active_temp_slots.push_back(s);
    }
}

void CodegenImpl::sync_struct_roots(FuncCtx& fctx, const VarStorage& vs) {
    if (vs.is_escaped_box || vs.is_capture || vs.struct_root_count == 0) return;
    uint64_t slot = vs.struct_root_base;
    auto sync_rec = [&](auto& self, llvm::Value* val_ptr, const Type* ty) -> void {
        if (ty->is_pointer() || ty->is_map()) {
            llvm::Value* p = builder_.CreateLoad(ptr_ty_, val_ptr);
            builder_.CreateStore(p, get_root_slot_ptr(fctx, slot++));
            return;
        }
        if (ty->is_slice() || ty->is_string()) {
            llvm::StructType* st = ty->is_slice() ? baf_slice_ty_ : baf_string_ty_;
            llvm::Value* data_ptr = builder_.CreateStructGEP(st, val_ptr, 0);
            llvm::Value* p = builder_.CreateLoad(ptr_ty_, data_ptr);
            builder_.CreateStore(p, get_root_slot_ptr(fctx, slot++));
            return;
        }
        if (ty->is_func() || ty->is_interface() || ty->is_any()) {
            llvm::StructType* st = ty->is_func() ? baf_closure_ty_ : baf_iface_ty_;
            llvm::Value* env_ptr = builder_.CreateStructGEP(st, val_ptr, 1);
            llvm::Value* p = builder_.CreateLoad(ptr_ty_, env_ptr);
            builder_.CreateStore(p, get_root_slot_ptr(fctx, slot++));
            return;
        }
        if (ty->is_array()) {
            if (count_gc_ptrs_in_type(ty->elem) == 0) return;
            llvm::Type* array_llvm = to_llvm_type(ty);
            for (uint64_t i = 0; i < ty->array_len; ++i) {
                self(self, builder_.CreateConstInBoundsGEP2_64(array_llvm, val_ptr, 0, i), ty->elem);
            }
            return;
        }
        if (ty->is_tuple()) {
            auto* st_llvm = llvm::cast<llvm::StructType>(to_llvm_type(ty));
            for (size_t i = 0; i < ty->tuple_elems.size(); ++i) {
                if (count_gc_ptrs_in_type(ty->tuple_elems[i]) > 0) {
                    llvm::Value* eptr = builder_.CreateStructGEP(st_llvm, val_ptr, static_cast<unsigned>(i));
                    self(self, eptr, ty->tuple_elems[i]);
                }
            }
            return;
        }
        if (ty->is_struct()) {
            llvm::StructType* st_llvm = struct_llvm_types_.at(ty);
            const auto& fields = ty->struct_info->fields;
            for (size_t i = 0; i < fields.size(); ++i) {
                if (count_gc_ptrs_in_type(fields[i].type) > 0) {
                    llvm::Value* fptr = builder_.CreateStructGEP(st_llvm, val_ptr, static_cast<unsigned>(i));
                    self(self, fptr, fields[i].type);
                }
            }
        }
    };
    sync_rec(sync_rec, vs.ptr, vs.type);
}

llvm::AllocaInst* CodegenImpl::create_entry_alloca(FuncCtx& fctx, llvm::Type* ty, const std::string& name) {
    llvm::IRBuilder<> tmp(&fctx.fn->getEntryBlock(), fctx.fn->getEntryBlock().begin());
    return tmp.CreateAlloca(ty, nullptr, name);
}

void CodegenImpl::emit_safepoint_poll(const FuncCtx& fctx) {
    if (sema_.uses_spawn && !fctx.is_runtime()) {
        builder_.CreateCall(task_safepoint_);
    }
}

llvm::Value* CodegenImpl::emit_gc_alloc_size(FuncCtx& fctx, uint64_t sz, llvm::Constant* desc,
                                             const std::string& name) {
    if (sema_.uses_spawn || sz > baf_size_classes::kMaxSmallBytes) {
        return builder_.CreateCall(gc_alloc_, {desc}, name);
    }
    // The runtime arms the fast path with a span of this type's size class.
    const uint64_t slot_size = baf_size_classes::slot_size_for(sz);

    llvm::Value* desc_ptr = builder_.CreateStructGEP(baf_gc_fast_ty_, gc_fast_global_, 0);
    llvm::Value* cur_ptr = builder_.CreateStructGEP(baf_gc_fast_ty_, gc_fast_global_, 1);
    llvm::Value* end_ptr = builder_.CreateStructGEP(baf_gc_fast_ty_, gc_fast_global_, 2);

    llvm::Value* fast_desc = builder_.CreateLoad(ptr_ty_, desc_ptr, "fast.desc");
    llvm::Value* fast_cur = builder_.CreateLoad(ptr_ty_, cur_ptr, "fast.cur");
    llvm::Value* fast_end = builder_.CreateLoad(ptr_ty_, end_ptr, "fast.end");

    llvm::Value* desc_ok = builder_.CreateICmpEQ(fast_desc, desc, "fast.desc_ok");
    llvm::Value* cur_ok = builder_.CreateICmpULT(fast_cur, fast_end, "fast.cur_ok");
    llvm::Value* ok = builder_.CreateAnd(desc_ok, cur_ok, "fast.ok");

    auto* fast_bb = llvm::BasicBlock::Create(*ctx_, "alloc.fast", fctx.fn);
    auto* slow_bb = llvm::BasicBlock::Create(*ctx_, "alloc.slow", fctx.fn);
    auto* merge_bb = llvm::BasicBlock::Create(*ctx_, "alloc.merge", fctx.fn);
    builder_.CreateCondBr(ok, fast_bb, slow_bb);

    builder_.SetInsertPoint(fast_bb);
    llvm::Value* next_cur = builder_.CreateInBoundsGEP(
        i8_ty_, fast_cur, llvm::ConstantInt::get(i64_ty_, slot_size), "fast.next");
    builder_.CreateStore(next_cur, cur_ptr);
    llvm::BasicBlock* fast_end_bb = builder_.GetInsertBlock();
    builder_.CreateBr(merge_bb);

    builder_.SetInsertPoint(slow_bb);
    llvm::Value* slow_ptr = builder_.CreateCall(gc_alloc_slow_, {desc}, "slow.ptr");
    llvm::BasicBlock* slow_end_bb = builder_.GetInsertBlock();
    builder_.CreateBr(merge_bb);

    builder_.SetInsertPoint(merge_bb);
    llvm::PHINode* phi = builder_.CreatePHI(ptr_ty_, 2, name);
    phi->addIncoming(fast_cur, fast_end_bb);
    phi->addIncoming(slow_ptr, slow_end_bb);
    return phi;
}

llvm::Value* CodegenImpl::emit_gc_alloc_inline(FuncCtx& fctx, const Type* elem_ty, llvm::Constant* desc,
                                               const std::string& name) {
    const uint64_t sz = mod_->getDataLayout().getTypeAllocSize(to_llvm_type(elem_ty));
    return emit_gc_alloc_size(fctx, sz, desc, name);
}

llvm::Value* CodegenImpl::emit_local_gc_alloc(FuncCtx& fctx, const Type* elem_ty, const std::string& name,
                                             SourceSpan span, std::string description) {
    llvm::Type* type = to_llvm_type(elem_ty);
    uint64_t size = mod_->getDataLayout().getTypeAllocSize(type);
    llvm::Constant* desc = get_or_create_type_desc(elem_ty);
    if (profile_ == BuildProfile::Optimized && size > 0 && size <= 4096) {
        // Objects with references can only live in the shadow frame, whose
        // words the collector scans, so they need pointer alignment and a
        // modest size to keep root scanning cheap.
        const bool has_refs = count_gc_ptrs_in_type(elem_ty) > 0;
        const uint64_t align = mod_->getDataLayout().getABITypeAlign(type).value();
        if (!has_refs || (size <= 512 && align <= 8 && fctx.gc_frame != nullptr)) {
            auto* allocation = builder_.CreateCall(gc_alloc_, {desc}, name);
            stack_candidates_.push_back({allocation, type, has_refs, span, diag_.file(),
                                         std::move(description)});
            return allocation;
        }
    }
    std::string_view reason = "ineligible for stack promotion";
    if (profile_ == BuildProfile::Debug) {
        reason = "debug build";
    } else if (size > 4096) {
        reason = "object exceeds stack promotion size limit";
    }
    report_heap_escape(diag_.file(), span, description, reason);
    return emit_gc_alloc_size(fctx, size, desc, name);
}

CodegenImpl::VarStorage CodegenImpl::alloc_local_var(FuncCtx& fctx, const std::string& name, const Type* ty,
                                                    const void* decl_node, SourceSpan span, unsigned arg_no) {
    VarStorage vs = alloc_local_storage(fctx, name, ty, decl_node, span);
    if (decl_node != nullptr) declare_debug_variable(fctx, name, vs, span, arg_no);
    return vs;
}

CodegenImpl::VarStorage CodegenImpl::alloc_local_storage(FuncCtx& fctx, const std::string& name, const Type* ty,
                                                        const void* decl_node, SourceSpan span) {
    if (fctx.gc_frame == nullptr) {
        llvm::AllocaInst* alloca = create_entry_alloca(fctx, to_llvm_type(ty), name);
        return VarStorage{ty, alloca, false, false, 0, 0, false};
    }
    bool escaped = (decl_node != nullptr && sema_.escaped_vars.contains(decl_node));
    if (escaped) {
        uint64_t slot = fctx.next_slot++;
        llvm::Value* slot_ptr = get_root_slot_ptr(fctx, slot);
        llvm::Value* box = emit_local_gc_alloc(fctx, ty, name + ".box", span,
                                              report_escapes_ ? std::format("variable '{}'", name) : std::string{});
        builder_.CreateStore(box, slot_ptr);
        VarStorage vs{ty, slot_ptr, false, true, 0, 0, false};
        fctx.decl_storage[decl_node] = vs;
        if (profile_ == BuildProfile::Optimized) {
            gc_frames_.at(fctx.fn).locals.push_back({slot_ptr, slot, 1});
        }
        return vs;
    }
    if (ty->is_pointer() || ty->is_map()) {
        uint64_t slot = fctx.next_slot++;
        llvm::Value* slot_ptr = get_root_slot_ptr(fctx, slot);
        if (profile_ == BuildProfile::Optimized && decl_node != nullptr) {
            gc_frames_.at(fctx.fn).locals.push_back({slot_ptr, slot, 1});
        }
        return VarStorage{ty, slot_ptr, true, false, 0, 0, false};
    }
    llvm::AllocaInst* alloca = create_entry_alloca(fctx, to_llvm_type(ty), name);
    size_t ptr_cnt = count_gc_ptrs_in_type(ty);
    uint64_t base = 0;
    if (ptr_cnt > 0) {
        base = fctx.next_slot;
        fctx.next_slot += ptr_cnt;
        if (profile_ == BuildProfile::Optimized && decl_node != nullptr) {
            gc_frames_.at(fctx.fn).locals.push_back({alloca, base, ptr_cnt});
        }
    }
    return VarStorage{ty, alloca, false, false, base, ptr_cnt, false};
}

llvm::Value* CodegenImpl::get_var_addr(const VarStorage& vs) {
    if (vs.is_escaped_box || vs.is_capture) {
        return builder_.CreateLoad(ptr_ty_, vs.ptr, "box.addr");
    }
    return vs.ptr;
}

const CodegenImpl::VarStorage* CodegenImpl::lookup_storage(FuncCtx& fctx, const std::string& name) const {
    for (auto it = fctx.scopes.rbegin(); it != fctx.scopes.rend(); ++it) {
        if (auto found = it->find(name); found != it->end()) {
            return &found->second;
        }
    }
    if (auto pkg_it = globals_.find(fctx.pkg_id); pkg_it != globals_.end()) {
        if (auto found = pkg_it->second.find(name); found != pkg_it->second.end()) {
            return &found->second;
        }
    }
    return nullptr;
}

void CodegenImpl::emit_pop_frame_if_needed(FuncCtx& fctx) {
    if (fctx.gc_frame != nullptr) {
        llvm::Value* prev_ptr = builder_.CreateStructGEP(
            fctx.gc_frame->getAllocatedType(), fctx.gc_frame, 0);
        llvm::Value* prev_val = builder_.CreateLoad(ptr_ty_, prev_ptr, "gc.prev");
        auto* pop = builder_.CreateStore(prev_val, fctx.gc_top_slot);
        if (profile_ == BuildProfile::Optimized) {
            gc_frames_.at(fctx.fn).pops.push_back(pop);
        }
    }
}

void CodegenImpl::clear_temp_roots(FuncCtx& fctx) {
    if (fctx.active_temp_slots.empty()) {
        return;
    }
    llvm::Value* null_ptr = llvm::ConstantPointerNull::get(ptr_ty_);
    for (uint64_t slot : fctx.active_temp_slots) {
        builder_.CreateStore(null_ptr, get_root_slot_ptr(fctx, slot));
    }
    fctx.active_temp_slots.clear();
}

void CodegenImpl::clear_scope_roots(FuncCtx& fctx, const std::unordered_map<std::string, VarStorage>& scope) {
    if (scope.empty() || fctx.gc_frame == nullptr) {
        return;
    }
    llvm::Value* null_ptr = llvm::ConstantPointerNull::get(ptr_ty_);
    for (const auto& [name, vs] : scope) {
        if (vs.is_capture) {
            continue;
        }
        if (vs.is_gc_ptr_slot || vs.is_escaped_box) {
            builder_.CreateStore(null_ptr, vs.ptr);
        } else if (vs.struct_root_count > 0) {
            for (uint64_t i = 0; i < vs.struct_root_count; ++i) {
                builder_.CreateStore(null_ptr, get_root_slot_ptr(fctx, vs.struct_root_base + i));
            }
        }
    }
}

void CodegenImpl::setup_gc_frame_and_defers(FuncCtx& fctx, bool has_env_root) {
    if (fctx.root_count > 0) {
        fctx.roots_arr_ty = llvm::ArrayType::get(ptr_ty_, fctx.root_count);
        auto* frame_ty = llvm::StructType::get(*ctx_, {ptr_ty_, i64_ty_, fctx.roots_arr_ty});
        fctx.gc_frame = builder_.CreateAlloca(frame_ty, nullptr, "gc.frame");

        llvm::Value* prev_ptr = builder_.CreateStructGEP(frame_ty, fctx.gc_frame, 0);
        fctx.gc_top_slot = sema_.uses_spawn ? builder_.CreateCall(gc_top_slot_, {}, "gc.top.slot")
                                          : static_cast<llvm::Value*>(gc_top_global_);
        llvm::Value* old_top = builder_.CreateLoad(ptr_ty_, fctx.gc_top_slot, "gc.old_top");
        auto* prev = builder_.CreateStore(old_top, prev_ptr);
        llvm::Value* cnt_ptr = builder_.CreateStructGEP(frame_ty, fctx.gc_frame, 1);
        auto* count = builder_.CreateStore(llvm::ConstantInt::get(i64_ty_, fctx.root_count), cnt_ptr);
        llvm::Value* roots_ptr = builder_.CreateStructGEP(frame_ty, fctx.gc_frame, 2);
        auto* init = builder_.CreateStore(llvm::Constant::getNullValue(fctx.roots_arr_ty), roots_ptr);

        auto* push = builder_.CreateStore(fctx.gc_frame, fctx.gc_top_slot);
        if (profile_ == BuildProfile::Optimized) {
            GcFrame& frame = gc_frames_[fctx.fn];
            frame.storage = fctx.gc_frame;
            frame.prev = prev;
            frame.count = count;
            frame.init = init;
            frame.push = push;
            frame.slots.reserve(fctx.root_count);
            for (uint64_t slot = 0; slot < fctx.root_count; ++slot) {
                auto* ptr = builder_.CreateConstInBoundsGEP2_64(
                    fctx.roots_arr_ty, roots_ptr, 0, slot, "gc.slot");
                frame.slots.push_back(llvm::cast<llvm::GetElementPtrInst>(ptr));
            }
        }
    }
    if (has_env_root && fctx.gc_frame != nullptr) {
        uint64_t slot = fctx.next_slot++;
        fctx.env_slot = get_root_slot_ptr(fctx, slot);
        builder_.CreateStore(&*fctx.fn->arg_begin(), fctx.env_slot);
    }
    if (fctx.has_delayed_calls) {
        fctx.call_env_root = get_root_slot_ptr(fctx, fctx.next_slot++);
    }
    if (fctx.has_defers) {
        uint64_t slot = fctx.next_slot++;
        fctx.defer_head_ptr = get_root_slot_ptr(fctx, slot);
        builder_.CreateStore(llvm::ConstantPointerNull::get(ptr_ty_), fctx.defer_head_ptr);
        if (fctx.return_type != nullptr && !fctx.return_type->is_void()) {
            fctx.ret_storage = alloc_local_var(fctx, "defer.ret", fctx.return_type, nullptr);
        }
        fctx.defer_exit_bb = llvm::BasicBlock::Create(*ctx_, "defer.exit", fctx.fn);
    }
}

} // namespace baf_lang::codegen_detail
