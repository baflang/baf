#include "codegen/llvm_codegen_internal.hpp"

#include <llvm/ADT/APInt.h>

#include <format>
#include <stdexcept>
#include <tuple>
#include <type_traits>

namespace baf_lang::codegen_detail {

llvm::Value* CodegenImpl::emit_map_call(const Type* map_ty, const FuncDecl* MapFuncs::*func,
                                        llvm::ArrayRef<llvm::Value*> args, const llvm::Twine& name) {
    const auto it = sema_.map_funcs.find(map_ty);
    if (it == sema_.map_funcs.end()) {
        throw std::logic_error(std::format("no functions for '{}': std/runtime is not loaded", map_ty->name));
    }
    llvm::Function* fn = get_llvm_func(it->second.*func);
    return builder_.CreateCall(fn, args, fn->getReturnType()->isVoidTy() ? llvm::Twine() : name);
}

llvm::Value* CodegenImpl::emit_map_probe_key(const Type* map_ty, const Expr* key, FuncCtx& fctx) {
    if (map_ty->key->is_string()) {
        if (const auto* call = std::get_if<CallExpr>(&key->node)) {
            const ResolvedCall& rc = sema_.calls.at(call);
            if (rc.kind == ResolvedCall::Kind::Conversion && call->args.size() == 1 &&
                sema_.expr_types.at(call->args[0].get())->is_slice()) {
                // The map reads the key only during the call and keeps no reference to it.
                llvm::Value* bytes = emit_expr(call->args[0].get(), fctx);
                llvm::Value* s = llvm::UndefValue::get(baf_string_ty_);
                s = builder_.CreateInsertValue(s, builder_.CreateExtractValue(bytes, 0, "probe.ptr"), 0);
                return builder_.CreateInsertValue(s, builder_.CreateExtractValue(bytes, 1, "probe.len"), 1, "probe.key");
            }
        }
    }
    return emit_expr(key, fctx);
}

std::pair<llvm::Value*, llvm::Value*> CodegenImpl::emit_map_get(FuncCtx& fctx, const Type* map_ty, llvm::Value* map,
                                                                llvm::Value* key) {
    llvm::Value* ptr = emit_map_call(map_ty, &MapFuncs::find, {map, key}, "map.find");
    llvm::Value* found = builder_.CreateIsNotNull(ptr, "map.found");
    llvm::BasicBlock* missing_bb = builder_.GetInsertBlock();
    auto* found_bb = llvm::BasicBlock::Create(*ctx_, "map.load", fctx.fn);
    auto* done_bb = llvm::BasicBlock::Create(*ctx_, "map.done", fctx.fn);
    builder_.CreateCondBr(found, found_bb, done_bb);
    builder_.SetInsertPoint(found_bb);
    llvm::Type* value_ty = to_llvm_type(map_ty->val);
    llvm::Value* loaded = builder_.CreateLoad(value_ty, ptr);
    builder_.CreateBr(done_bb);
    builder_.SetInsertPoint(done_bb);
    llvm::PHINode* value = builder_.CreatePHI(value_ty, 2, "map.value");
    value->addIncoming(loaded, found_bb);
    value->addIncoming(llvm::Constant::getNullValue(value_ty), missing_bb);
    return {value, found};
}

llvm::Value* CodegenImpl::to_i64(llvm::Value* v, const Type* ty) {
    if (ty->kind == TypeKind::I64 || ty->kind == TypeKind::U64) {
        return v;
    }
    return ty->is_signed() ? builder_.CreateSExt(v, i64_ty_) : builder_.CreateZExt(v, i64_ty_);
}

void CodegenImpl::emit_bounds_check(FuncCtx& fctx, llvm::Value* idx, llvm::Value* len) {
    llvm::Value* oob = builder_.CreateICmpUGE(idx, len, "oob");
    auto* panic_bb = llvm::BasicBlock::Create(*ctx_, "bounds.panic", fctx.fn);
    auto* ok_bb = llvm::BasicBlock::Create(*ctx_, "bounds.ok", fctx.fn);
    builder_.CreateCondBr(oob, panic_bb, ok_bb);
    builder_.SetInsertPoint(panic_bb);
    builder_.CreateCall(bounds_panic_, {idx, len, site_location(fctx, fctx.cur_span)});
    builder_.CreateUnreachable();
    builder_.SetInsertPoint(ok_bb);
}

void CodegenImpl::emit_slice_bounds_check(FuncCtx& fctx, llvm::Value* low, llvm::Value* high, llvm::Value* max_len) {
    llvm::Value* bad1 = builder_.CreateICmpUGT(low, high, "slice.oob1");
    llvm::Value* bad2 = builder_.CreateICmpUGT(high, max_len, "slice.oob2");
    llvm::Value* oob = builder_.CreateOr(bad1, bad2, "slice.oob");
    auto* panic_bb = llvm::BasicBlock::Create(*ctx_, "slice.panic", fctx.fn);
    auto* ok_bb = llvm::BasicBlock::Create(*ctx_, "slice.ok", fctx.fn);
    builder_.CreateCondBr(oob, panic_bb, ok_bb);
    builder_.SetInsertPoint(panic_bb);
    builder_.CreateCall(slice_bounds_panic_, {low, high, max_len, site_location(fctx, fctx.cur_span)});
    builder_.CreateUnreachable();
    builder_.SetInsertPoint(ok_bb);
}

void CodegenImpl::emit_nil_ptr_check(FuncCtx& fctx, llvm::Value* ptr) {
    // The runtime trusts its own pointers. A nil one faults, which also ends the program with a trace.
    if (fctx.is_runtime() && sema_.packages[fctx.pkg_id].std_package_path == "runtime") return;
    llvm::Value* is_nil = builder_.CreateICmpEQ(
        ptr, llvm::ConstantPointerNull::get(ptr_ty_), "ptr.is_nil");
    auto* panic_bb = llvm::BasicBlock::Create(*ctx_, "ptr.panic", fctx.fn);
    auto* ok_bb = llvm::BasicBlock::Create(*ctx_, "ptr.ok", fctx.fn);
    builder_.CreateCondBr(is_nil, panic_bb, ok_bb);
    builder_.SetInsertPoint(panic_bb);
    builder_.CreateCall(nil_ptr_panic_, {site_location(fctx, fctx.cur_span)});
    builder_.CreateUnreachable();
    builder_.SetInsertPoint(ok_bb);
}

llvm::Value* CodegenImpl::emit_int_div_rem(FuncCtx& fctx, TokenKind op, const Type* ty,
                                           llvm::Value* lhs, llvm::Value* rhs) {
    const bool is_div = (op == TokenKind::Slash || op == TokenKind::SlashAssign);
    llvm::Type* int_ty = lhs->getType();
    llvm::Value* zero = llvm::ConstantInt::get(int_ty, 0);
    llvm::Value* is_zero = builder_.CreateICmpEQ(rhs, zero, "div.is_zero");
    auto* panic_bb = llvm::BasicBlock::Create(*ctx_, "div.panic", fctx.fn);
    auto* ok_bb = llvm::BasicBlock::Create(*ctx_, "div.ok", fctx.fn);
    builder_.CreateCondBr(is_zero, panic_bb, ok_bb);
    builder_.SetInsertPoint(panic_bb);
    builder_.CreateCall(div_zero_panic_, {site_location(fctx, fctx.cur_span)});
    builder_.CreateUnreachable();
    builder_.SetInsertPoint(ok_bb);

    if (!ty->is_signed()) {
        return is_div ? builder_.CreateUDiv(lhs, rhs) : builder_.CreateURem(lhs, rhs);
    }

    llvm::Value* min_val = llvm::ConstantInt::get(
        *ctx_, llvm::APInt::getSignedMinValue(ty->bit_width()));
    llvm::Value* neg_one = llvm::ConstantInt::getAllOnesValue(int_ty);
    llvm::Value* is_overflow = builder_.CreateAnd(
        builder_.CreateICmpEQ(lhs, min_val, "div.is_min"),
        builder_.CreateICmpEQ(rhs, neg_one, "div.is_neg1"),
        "div.overflow");
    auto* safe_bb = llvm::BasicBlock::Create(*ctx_, "div.safe", fctx.fn);
    auto* merge_bb = llvm::BasicBlock::Create(*ctx_, "div.merge", fctx.fn);
    llvm::BasicBlock* ovf_bb = builder_.GetInsertBlock();
    builder_.CreateCondBr(is_overflow, merge_bb, safe_bb);

    builder_.SetInsertPoint(safe_bb);
    llvm::Value* res = is_div ? builder_.CreateSDiv(lhs, rhs) : builder_.CreateSRem(lhs, rhs);
    llvm::BasicBlock* safe_end = builder_.GetInsertBlock();
    builder_.CreateBr(merge_bb);

    builder_.SetInsertPoint(merge_bb);
    llvm::PHINode* phi = builder_.CreatePHI(int_ty, 2, "div.res");
    phi->addIncoming(is_div ? min_val : zero, ovf_bb);
    phi->addIncoming(res, safe_end);
    return phi;
}

llvm::Value* CodegenImpl::emit_int_shift(FuncCtx& fctx, TokenKind op, const Type* ty,
                                         llvm::Value* lhs, llvm::Value* rhs) {
    llvm::Type* int_ty = lhs->getType();
    const unsigned width = ty->bit_width();
    llvm::Value* zero = llvm::ConstantInt::get(int_ty, 0);
    if (ty->is_signed()) {
        llvm::Value* is_neg = builder_.CreateICmpSLT(rhs, zero, "shift.is_neg");
        auto* panic_bb = llvm::BasicBlock::Create(*ctx_, "shift.panic", fctx.fn);
        auto* ok_bb = llvm::BasicBlock::Create(*ctx_, "shift.ok", fctx.fn);
        builder_.CreateCondBr(is_neg, panic_bb, ok_bb);
        builder_.SetInsertPoint(panic_bb);
        builder_.CreateCall(neg_shift_panic_, {site_location(fctx, fctx.cur_span)});
        builder_.CreateUnreachable();
        builder_.SetInsertPoint(ok_bb);
    }

    llvm::Value* width_val = llvm::ConstantInt::get(int_ty, width);
    llvm::Value* in_range = builder_.CreateICmpULT(rhs, width_val, "shift.in_range");
    llvm::Value* safe_rhs = builder_.CreateSelect(in_range, rhs, zero, "shift.amt");
    llvm::Value* shifted = nullptr;
    llvm::Value* overflow_val = zero;
    if (op == TokenKind::Shl) {
        shifted = builder_.CreateShl(lhs, safe_rhs, "shl");
    } else if (ty->is_signed()) {
        shifted = builder_.CreateAShr(lhs, safe_rhs, "ashr");
        overflow_val = builder_.CreateAShr(
            lhs, llvm::ConstantInt::get(int_ty, width - 1), "ashr.sat");
    } else {
        shifted = builder_.CreateLShr(lhs, safe_rhs, "lshr");
    }
    return builder_.CreateSelect(in_range, shifted, overflow_val, "shift.res");
}

// Reports whether emit_lvalue can give the address of b without copying it.
bool CodegenImpl::is_gep_lvalue_base(const Expr* b) const {
    if (b == nullptr || sema_.comptime_expr_values.contains(b)) {
        return false;
    }
    if (std::holds_alternative<IdentExpr>(b->node)) {
        return true;
    }
    if (const auto* un = std::get_if<UnaryExpr>(&b->node)) {
        return un->op == TokenKind::Star;
    }
    if (const auto* idx = std::get_if<IndexExpr>(&b->node)) {
        const Type* ib = sema_.expr_types.at(idx->base.get());
        return ib && (ib->is_slice() || (ib->is_array() && is_gep_lvalue_base(idx->base.get())));
    }
    if (const auto* fe = std::get_if<FieldExpr>(&b->node)) {
        if (sema_.qualified_globals.contains(fe)) {
            return true;
        }
        if (auto fit = sema_.fields.find(fe); fit != sema_.fields.end() && fit->second.auto_deref) {
            return true;
        }
        return is_gep_lvalue_base(fe->base.get());
    }
    return false;
}

// Returns the address of an element of an array, after checking the index.
llvm::Value* CodegenImpl::emit_array_elem_ptr(const IndexExpr& idx, FuncCtx& fctx, const VarStorage** out_root_sync) {
    const Type* array_ty = sema_.expr_types.at(idx.base.get());
    llvm::Type* array_llvm = to_llvm_type(array_ty);
    llvm::Value* base_ptr = nullptr;
    if (is_gep_lvalue_base(idx.base.get())) {
        base_ptr = emit_lvalue(idx.base.get(), fctx, out_root_sync);
    } else {
        llvm::Value* value = emit_expr(idx.base.get(), fctx);
        base_ptr = create_entry_alloca(fctx, array_llvm, "array.tmp");
        builder_.CreateStore(value, base_ptr);
    }
    llvm::Value* i64_idx = to_i64(emit_expr(idx.index.get(), fctx), sema_.expr_types.at(idx.index.get()));
    emit_bounds_check(fctx, i64_idx, llvm::ConstantInt::get(i64_ty_, array_ty->array_len));
    return builder_.CreateInBoundsGEP(array_llvm, base_ptr, {llvm::ConstantInt::get(i64_ty_, 0), i64_idx});
}

llvm::Value* CodegenImpl::emit_lvalue(const Expr* e, FuncCtx& fctx, const VarStorage** out_root_sync) {
    SpanScope span_scope(*this, fctx, e->span);
    if (const auto* id = std::get_if<IdentExpr>(&e->node)) {
        const VarStorage* vs = lookup_storage(fctx, id->name);
        if (out_root_sync && vs && !vs->is_escaped_box && vs->struct_root_count > 0) {
            *out_root_sync = vs;
        }
        return get_var_addr(*vs);
    }
    if (const auto* fe = std::get_if<FieldExpr>(&e->node)) {
        if (auto qit = sema_.qualified_globals.find(fe); qit != sema_.qualified_globals.end()) {
            return globals_.at(qit->second.pkg_id).at(qit->second.name).ptr;
        }
        const ResolvedField& rf = sema_.fields.at(fe);
        llvm::Value* base_ptr = nullptr;
        if (rf.auto_deref) {
            base_ptr = emit_expr(fe->base.get(), fctx);
            emit_nil_ptr_check(fctx, base_ptr);
        } else {
            base_ptr = emit_lvalue(fe->base.get(), fctx, out_root_sync);
        }
        llvm::StructType* st_llvm = struct_llvm_types_.at(rf.struct_type);
        return builder_.CreateStructGEP(st_llvm, base_ptr, static_cast<unsigned>(rf.field_index));
    }
    if (const auto* idx = std::get_if<IndexExpr>(&e->node)) {
        const Type* base_ty = sema_.expr_types.at(idx->base.get());
        if (base_ty->is_array()) {
            return emit_array_elem_ptr(*idx, fctx, out_root_sync);
        }
        llvm::Value* slice_val = emit_expr(idx->base.get(), fctx);
        llvm::Value* raw_i = emit_expr(idx->index.get(), fctx);
        llvm::Value* i64_idx = to_i64(raw_i, sema_.expr_types.at(idx->index.get()));
        llvm::Value* data_ptr = builder_.CreateExtractValue(slice_val, 0);
        llvm::Value* len_val = builder_.CreateExtractValue(slice_val, 1);
        emit_bounds_check(fctx, i64_idx, len_val);
        return builder_.CreateInBoundsGEP(to_llvm_type(base_ty->elem), data_ptr, i64_idx);
    }
    if (const auto* un = std::get_if<UnaryExpr>(&e->node)) {
        if (un->op == TokenKind::Star) {
            llvm::Value* ptr = emit_expr(un->operand.get(), fctx);
            emit_nil_ptr_check(fctx, ptr);
            return ptr;
        }
    }
    return nullptr;
}

llvm::Constant* CodegenImpl::get_or_create_itable(const Type* src_ty, const Type* iface_ty) {
    auto key = std::make_pair(src_ty, iface_ty);
    if (auto it = itables_.find(key); it != itables_.end()) {
        return it->second;
    }

    const InterfaceInfo* iinfo = iface_ty->interface_info;
    std::vector<llvm::Constant*> entries;
    entries.reserve(1 + iinfo->methods.size());
    entries.push_back(get_or_create_type_desc(src_ty));

    const uint64_t id = itable_counter_++;
    for (size_t k = 0; k < iinfo->methods.size(); ++k) {
        const InterfaceMethodSig& im = iinfo->methods[k];
        // A method's thunk is the same in every table of src_ty.
        llvm::Function*& shared = ithunks_[{src_ty, im.name}];
        if (shared != nullptr) {
            entries.push_back(shared);
            continue;
        }
        std::vector<llvm::Type*> p_tys{ptr_ty_};
        for (const Type* pt : im.params) {
            p_tys.push_back(to_llvm_type(pt));
        }
        auto* thunk_fty = llvm::FunctionType::get(to_llvm_type(im.return_type), p_tys, false);
        auto* thunk = llvm::Function::Create(
            thunk_fty, llvm::Function::InternalLinkage,
            std::format("__baf_ithunk_{}_{}_{}", id, k, im.name), *mod_);
        shared = thunk;

        {
            llvm::IRBuilderBase::InsertPointGuard guard(builder_);
            auto* bb = llvm::BasicBlock::Create(*ctx_, "entry", thunk);
            builder_.SetInsertPoint(bb);
            auto ait = thunk->arg_begin();
            llvm::Value* data_ptr = &*ait++;
            data_ptr->setName("data");

            llvm::Value* call_res = nullptr;
            {
                const Type* base_ty = src_ty->is_pointer() ? src_ty->elem : src_ty;
                const FuncDecl* mfn = base_ty->type_methods().at(im.name);
                const FuncSig& msig = sema_.func_sigs.at(mfn);
                llvm::Function* target = get_llvm_func(mfn);
                std::vector<llvm::Value*> fwd_args;
                if (src_ty->is_pointer() && msig.receiver_type->is_pointer()) {
                    fwd_args.push_back(data_ptr);
                } else {
                    const Type* val_ty = src_ty->is_pointer() ? src_ty->elem : src_ty;
                    fwd_args.push_back(builder_.CreateLoad(to_llvm_type(val_ty), data_ptr, "recv.val"));
                }
                for (; ait != thunk->arg_end(); ++ait) {
                    fwd_args.push_back(&*ait);
                }
                // An interface call cannot pass its location, so a tracked method reports its declaration.
                append_location_arg(mfn, fwd_args, nullptr);
                call_res = builder_.CreateCall(target, fwd_args);
            }

            if (im.return_type->is_void()) {
                builder_.CreateRetVoid();
            } else {
                builder_.CreateRet(call_res);
            }
        }
        entries.push_back(thunk);
    }

    auto* arr_ty = llvm::ArrayType::get(ptr_ty_, entries.size());
    auto* arr_init = llvm::ConstantArray::get(arr_ty, entries);
    auto* gv = new llvm::GlobalVariable(
        *mod_, arr_ty, true, llvm::GlobalValue::InternalLinkage,
        arr_init, std::format("__baf_itab_{}", id));
    gv->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
    itables_.emplace(key, gv);
    return gv;
}

llvm::Value* CodegenImpl::emit_box_interface(llvm::Value* val, const Type* src_ty, const Type* dst_iface,
                                             FuncCtx& fctx, SourceSpan span) {
    if (src_ty == dst_iface) {
        return val;
    }
    if (src_ty->is_interface() || src_ty->is_any()) {
        return emit_convert_interface(val, src_ty, dst_iface);
    }
    note_boxed_type(src_ty);
    // An any uses the interface layout with a type descriptor in place of the method table.
    llvm::Constant* itab = dst_iface->is_any() ? get_or_create_type_desc(src_ty)
                                              : get_or_create_itable(src_ty, dst_iface);
    if (src_ty->is_pointer()) {
        llvm::Value* out = llvm::UndefValue::get(baf_iface_ty_);
        out = builder_.CreateInsertValue(out, itab, 0);
        out = builder_.CreateInsertValue(out, val, 1);
        return out;
    }
    if (report_escapes_) {
        report_heap_escape(diag_.file(), span, std::format("value of type '{}'", src_ty->name),
                           dst_iface->is_any() ? "boxed as any" : "boxed as interface");
    }
    llvm::Constant* desc = get_or_create_type_desc(src_ty);
    llvm::Value* box = emit_gc_alloc_inline(fctx, src_ty, desc, "iface.box");
    builder_.CreateStore(val, box);
    llvm::Value* out = llvm::UndefValue::get(baf_iface_ty_);
    out = builder_.CreateInsertValue(out, itab, 0);
    out = builder_.CreateInsertValue(out, box, 1);
    return out;
}

void CodegenImpl::note_boxed_type(const Type* ty) {
    if (boxed_type_set_.insert(ty).second) {
        boxed_types_.push_back(ty);
    }
}

llvm::Constant* CodegenImpl::get_or_create_iface_key(const Type* iface, size_t pkg_id) {
    if (auto it = iface_keys_.find({iface, pkg_id}); it != iface_keys_.end()) {
        return it->second;
    }
    // Not unnamed_addr: the key's address must be distinct from every other key's.
    auto* key = new llvm::GlobalVariable(*mod_, llvm::Type::getInt8Ty(*ctx_), true,
                                         llvm::GlobalValue::PrivateLinkage,
                                         llvm::ConstantInt::get(llvm::Type::getInt8Ty(*ctx_), 0),
                                         "__baf_ikey_" + iface->name);
    key->setAlignment(llvm::Align(1));
    iface_keys_.emplace(std::pair{iface, pkg_id}, key);
    runtime_iface_targets_.emplace_back(iface, pkg_id);
    return key;
}

llvm::Value* CodegenImpl::emit_dynamic_type_desc(llvm::Value* val, const Type* ty) {
    llvm::Value* tag = builder_.CreateExtractValue(val, 0, "dyn.tag");
    if (ty->is_any()) {
        return tag;
    }
    // Slot 0 of a method table is the descriptor. A nil interface reads a null slot instead.
    if (null_itab_slot_ == nullptr) {
        null_itab_slot_ = new llvm::GlobalVariable(*mod_, ptr_ty_, true, llvm::GlobalValue::PrivateLinkage,
                                                   llvm::ConstantPointerNull::get(ptr_ty_), "__baf_null_itab");
        null_itab_slot_->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
    }
    llvm::Value* is_nil = builder_.CreateICmpEQ(tag, llvm::ConstantPointerNull::get(ptr_ty_), "dyn.is_nil");
    llvm::Value* slot = builder_.CreateSelect(is_nil, null_itab_slot_, tag, "dyn.slot");
    auto* load = builder_.CreateLoad(ptr_ty_, slot, "dyn.desc");
    load->setMetadata(llvm::LLVMContext::MD_invariant_load, llvm::MDNode::get(*ctx_, {}));
    return load;
}

llvm::Value* CodegenImpl::emit_find_itab(llvm::Value* desc, const Type* iface, size_t pkg_id) {
    llvm::Value* addr = builder_.CreateCall(rt_itab_find_, {desc, get_or_create_iface_key(iface, pkg_id)},
                                            "itab.addr");
    return builder_.CreateIntToPtr(addr, ptr_ty_, "itab");
}

llvm::Value* CodegenImpl::emit_convert_interface(llvm::Value* val, const Type* src_ty, const Type* dst_ty) {
    if (src_ty == dst_ty) {
        return val;
    }
    llvm::Value* data = builder_.CreateExtractValue(val, 1, "conv.data");
    llvm::Value* tag;
    if (dst_ty->is_any()) {
        tag = emit_dynamic_type_desc(val, src_ty);
    } else {
        // A table whose leading methods match dst's can serve as dst's table too.
        const auto& src_methods = src_ty->interface_info->methods;
        const auto& dst_methods = dst_ty->interface_info->methods;
        bool prefix = !src_ty->is_any() && dst_methods.size() <= src_methods.size();
        for (size_t k = 0; prefix && k < dst_methods.size(); ++k) {
            prefix = src_methods[k].name == dst_methods[k].name;
        }
        if (prefix) {
            return val;
        }
        // The source's methods were checked when the value was stored, so privacy does not apply.
        tag = emit_find_itab(emit_dynamic_type_desc(val, src_ty), dst_ty, any_package_id);
    }
    llvm::Value* out = llvm::UndefValue::get(baf_iface_ty_);
    out = builder_.CreateInsertValue(out, tag, 0);
    out = builder_.CreateInsertValue(out, data, 1);
    return out;
}

bool CodegenImpl::add_runtime_itabs() {
    const size_t pending_before = pending_funcs_.size();
    const size_t type_count = boxed_types_.size();
    const size_t target_count = runtime_iface_targets_.size();
    for (size_t ti = 0; ti < type_count; ++ti) {
        for (size_t di = 0; di < target_count; ++di) {
            if (ti < paired_types_ && di < paired_targets_) {
                continue;
            }
            const Type* ty = boxed_types_[ti];
            const auto [iface, pkg_id] = runtime_iface_targets_[di];
            if (type_satisfies_interface(ty, iface, sema_, pkg_id)) {
                runtime_itabs_[ty].emplace_back(iface_keys_.at({iface, pkg_id}), get_or_create_itable(ty, iface));
            }
        }
    }
    paired_types_ = type_count;
    paired_targets_ = target_count;
    return pending_funcs_.size() != pending_before || boxed_types_.size() != type_count ||
           runtime_iface_targets_.size() != target_count;
}

void CodegenImpl::finish_runtime_itabs() {
    for (const Type* ty : boxed_types_) {
        auto it = runtime_itabs_.find(ty);
        if (it == runtime_itabs_.end()) {
            continue;
        }
        std::vector<llvm::Constant*> entries;
        for (const auto& [key, itab] : it->second) {
            entries.push_back(key);
            entries.push_back(itab);
        }
        entries.push_back(llvm::ConstantPointerNull::get(ptr_ty_));
        auto* arr_ty = llvm::ArrayType::get(ptr_ty_, entries.size());
        auto* list = new llvm::GlobalVariable(*mod_, arr_ty, true, llvm::GlobalValue::PrivateLinkage,
                                              llvm::ConstantArray::get(arr_ty, entries),
                                              "__baf_itabs_" + ty->name);
        list->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
        auto* desc = llvm::cast<llvm::GlobalVariable>(get_or_create_type_desc(ty));
        auto* init = llvm::cast<llvm::ConstantStruct>(desc->getInitializer());
        std::vector<llvm::Constant*> fields;
        for (unsigned i = 0; i < init->getNumOperands(); ++i) {
            fields.push_back(init->getOperand(i));
        }
        fields[5] = list;
        desc->setInitializer(llvm::ConstantStruct::get(baf_type_desc_ty_, fields));
    }
}

llvm::Value* CodegenImpl::emit_string_concat(llvm::Value* lhs, llvm::Value* rhs, FuncCtx& fctx) {
    llvm::AllocaInst* a_tmp = create_entry_alloca(fctx, baf_string_ty_, "strcat.a");
    llvm::AllocaInst* b_tmp = create_entry_alloca(fctx, baf_string_ty_, "strcat.b");
    llvm::AllocaInst* out_tmp = create_entry_alloca(fctx, baf_string_ty_, "strcat.out");
    builder_.CreateStore(lhs, a_tmp);
    builder_.CreateStore(rhs, b_tmp);
    llvm::Constant* u8_desc = get_or_create_type_desc(sema_.types.u8_t());
    builder_.CreateCall(str_concat_into_, {a_tmp, b_tmp, u8_desc, out_tmp});
    return builder_.CreateLoad(baf_string_ty_, out_tmp, "strcat.res");
}

llvm::Value* CodegenImpl::emit_expr(const Expr* e, FuncCtx& fctx) {
    llvm::Value* val = emit_expr_raw(e, fctx);
    if (auto cit = sema_.iface_coercions.find(e); cit != sema_.iface_coercions.end()) {
        val = emit_box_interface(val, sema_.expr_types.at(e), cit->second, fctx, e->span);
        if (auto sit = fctx.iface_temp_root_slots.find(e); sit != fctx.iface_temp_root_slots.end()) {
            uint64_t slot = fctx.var_root_count + sit->second;
            llvm::Value* data_ptr = builder_.CreateExtractValue(val, 1, "iface.temp.root");
            builder_.CreateStore(data_ptr, get_root_slot_ptr(fctx, slot));
            fctx.active_temp_slots.push_back(slot);
        }
    }
    if (auto tuple = sema_.any_tuple_coercions.find(e); tuple != sema_.any_tuple_coercions.end()) {
        const auto& original = sema_.expr_types.at(e)->tuple_elems;
        const auto& coerced = tuple->second->tuple_elems;
        uint64_t slot = fctx.var_root_count + fctx.any_tuple_root_slots.at(e);
        llvm::Value* result = llvm::UndefValue::get(to_llvm_type(tuple->second));
        for (unsigned i = 0; i < original.size(); ++i) {
            llvm::Value* element = builder_.CreateExtractValue(val, i);
            if (original[i] != coerced[i]) {
                element = emit_box_interface(element, original[i], coerced[i], fctx, e->span);
                builder_.CreateStore(builder_.CreateExtractValue(element, 1), get_root_slot_ptr(fctx, slot));
                fctx.active_temp_slots.push_back(slot++);
            }
            result = builder_.CreateInsertValue(result, element, i);
        }
        return result;
    }
    return val;
}

llvm::Constant* CodegenImpl::emit_const_val(const ConstVal& cv) {
    const Type* ty = cv.type;
    if (ty == nullptr) {
        return llvm::ConstantInt::get(i64_ty_, 0);
    }
    if (ty->is_bool()) {
        return llvm::ConstantInt::get(bool_ty_, cv.bool_val ? 1 : 0);
    }
    if (ty->is_signed()) {
        return llvm::ConstantInt::get(to_llvm_type(ty), static_cast<uint64_t>(cv.i64_val), true);
    }
    if (ty->is_unsigned()) {
        return llvm::ConstantInt::get(to_llvm_type(ty), cv.u64_val, false);
    }
    if (ty->is_float()) {
        return llvm::ConstantFP::get(to_llvm_type(ty), cv.f64_val);
    }
    if (ty->is_string()) {
        llvm::Constant* str_ptr = create_global_string(cv.str_val, ".cstr");
        return llvm::ConstantStruct::get(
            baf_string_ty_,
            {str_ptr, llvm::ConstantInt::get(i64_ty_, static_cast<uint64_t>(cv.str_val.size()))});
    }
    if (ty->is_struct()) {
        llvm::StructType* st_llvm = struct_llvm_types_.at(ty);
        std::vector<llvm::Constant*> elems;
        elems.reserve(cv.struct_fields.size());
        for (const auto& fc : cv.struct_fields) {
            elems.push_back(emit_const_val(fc));
        }
        if (cv.payload != nullptr) {
            set_payload_slots(*cv.payload, *ty->enum_info, elems);
        }
        return llvm::ConstantStruct::get(st_llvm, elems);
    }
    if (ty->is_array()) {
        auto* array_llvm = llvm::cast<llvm::ArrayType>(to_llvm_type(ty));
        if (cv.struct_fields.empty()) {
            return llvm::Constant::getNullValue(array_llvm);
        }
        std::vector<llvm::Constant*> elems;
        elems.reserve(ty->array_len);
        for (const auto& ec : cv.struct_fields) {
            elems.push_back(emit_const_val(ec));
        }
        elems.resize(ty->array_len, llvm::Constant::getNullValue(array_llvm->getElementType()));
        return llvm::ConstantArray::get(array_llvm, elems);
    }
    if (ty->is_slice() && (cv.object != nullptr || cv.bool_val)) {
        // An empty slice that is not nil needs an address too.
        llvm::Constant* data = cv.object != nullptr ? static_address(cv) : create_global_string("", ".empty");
        return llvm::ConstantStruct::get(
            baf_slice_ty_, {data, llvm::ConstantInt::get(i64_ty_, static_cast<uint64_t>(cv.i64_val)),
                            llvm::ConstantInt::get(i64_ty_, cv.u64_val)});
    }
    if ((ty->is_interface() || ty->is_any()) && (cv.object != nullptr || !cv.struct_fields.empty())) {
        const Type* held = cv.object != nullptr ? cv.object->init.type : cv.struct_fields[0].type;
        note_boxed_type(held);
        return llvm::ConstantStruct::get(
            baf_iface_ty_, {ty->is_any() ? get_or_create_type_desc(held) : get_or_create_itable(held, ty),
                            cv.object != nullptr ? static_address(cv) : emit_const_val(cv.struct_fields[0])});
    }
    if (cv.object != nullptr) {
        return static_address(cv);
    }
    if (cv.func != nullptr) {
        return llvm::ConstantStruct::get(
            baf_closure_ty_, {get_or_create_fn_wrapper(cv.func), llvm::ConstantPointerNull::get(ptr_ty_)});
    }
    return llvm::Constant::getNullValue(to_llvm_type(ty));
}

llvm::Value* CodegenImpl::emit_expr_raw(const Expr* e, FuncCtx& fctx) {
    SpanScope span_scope(*this, fctx, e->span);
    const Type* ty = sema_.expr_types.at(e);
    if (auto cit = sema_.comptime_expr_values.find(e); cit != sema_.comptime_expr_values.end()) {
        return emit_const_val(cit->second);
    }
    if (auto fit = sema_.comptime_field_access.find(e); fit != sema_.comptime_field_access.end()) {
        const auto& call = std::get<CallExpr>(e->node);
        const ComptimeFieldAccess& cfa = fit->second;
        llvm::StructType* st_llvm = struct_llvm_types_.at(cfa.struct_type);
        if (cfa.is_ptr_access) {
            llvm::Value* base_ptr = cfa.auto_deref
                                        ? emit_expr(call.args[0].get(), fctx)
                                        : emit_lvalue(call.args[0].get(), fctx);
            llvm::Value* fptr = builder_.CreateStructGEP(
                st_llvm, base_ptr, static_cast<unsigned>(cfa.field_index), "cf.ptr");
            record_temp_root(fctx, e, ty, fptr);
            return fptr;
        }
        llvm::Value* res = nullptr;
        if (cfa.auto_deref) {
            llvm::Value* base_ptr = emit_expr(call.args[0].get(), fctx);
            llvm::Value* fptr = builder_.CreateStructGEP(
                st_llvm, base_ptr, static_cast<unsigned>(cfa.field_index), "cf.fptr");
            res = builder_.CreateLoad(to_llvm_type(ty), fptr, "cf.val");
        } else {
            llvm::Value* st_val = emit_expr(call.args[0].get(), fctx);
            res = builder_.CreateExtractValue(st_val, static_cast<unsigned>(cfa.field_index), "cf.val");
        }
        record_temp_root(fctx, e, ty, res);
        return res;
    }
    return std::visit([&](const auto& node) -> llvm::Value* {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, IntLitExpr>) {
            if (ty->is_float()) {
                return llvm::ConstantFP::get(to_llvm_type(ty), static_cast<double>(node.value));
            }
            return llvm::ConstantInt::get(to_llvm_type(ty), node.value, ty->is_signed());
        } else if constexpr (std::is_same_v<T, FloatLitExpr>) {
            return llvm::ConstantFP::get(to_llvm_type(ty), node.value);
        } else if constexpr (std::is_same_v<T, BoolLitExpr>) {
            return llvm::ConstantInt::get(bool_ty_, node.value ? 1 : 0);
        } else if constexpr (std::is_same_v<T, StringLitExpr>) {
            llvm::Constant* str_ptr = create_global_string(node.value, ".str");
            llvm::Value* agg = llvm::UndefValue::get(baf_string_ty_);
            agg = builder_.CreateInsertValue(agg, str_ptr, 0);
            agg = builder_.CreateInsertValue(
                agg, llvm::ConstantInt::get(i64_ty_, static_cast<uint64_t>(node.value.size())), 1);
            return agg;
        } else if constexpr (std::is_same_v<T, NilExpr>) {
            if (ty->is_slice()) return llvm::Constant::getNullValue(baf_slice_ty_);
            if (ty->is_func()) return llvm::Constant::getNullValue(baf_closure_ty_);
            if (ty->is_interface() || ty->is_any()) return llvm::Constant::getNullValue(baf_iface_ty_);
            return llvm::ConstantPointerNull::get(ptr_ty_);
        } else if constexpr (std::is_same_v<T, IdentExpr>) {
            if (auto fvit = sema_.func_values.find(e); fvit != sema_.func_values.end()) {
                const FuncDecl* fn = fvit->second;
                llvm::Function* wrap = get_or_create_fn_wrapper(
                    fn, sema_.func_sigs.at(fn).track_caller ? site_location(fctx, e->span) : nullptr);
                return llvm::ConstantStruct::get(
                    baf_closure_ty_, {wrap, llvm::ConstantPointerNull::get(ptr_ty_)});
            }
            const VarStorage* vs = lookup_storage(fctx, node.name);
            llvm::Value* val = builder_.CreateLoad(to_llvm_type(ty), get_var_addr(*vs), node.name);
            record_temp_root(fctx, e, ty, val);
            return val;
        } else if constexpr (std::is_same_v<T, UnaryExpr>) {
            if (node.op == TokenKind::Amp) {
                if (is_struct_lit_addr(node)) {
                    const Type* elem_ty = ty->elem;
                    llvm::Value* val = emit_expr(node.operand.get(), fctx);
                    llvm::Value* ptr = emit_local_gc_alloc(
                        fctx, elem_ty, "lit.ptr", e->span,
                        report_escapes_ ? std::format("&{}{{...}}", elem_ty->name) : std::string{});
                    builder_.CreateStore(val, ptr);
                    record_temp_root(fctx, e, ty, ptr);
                    return ptr;
                }
                return emit_lvalue(node.operand.get(), fctx);
            }
            if (node.op == TokenKind::Star) {
                llvm::Value* ptr = emit_expr(node.operand.get(), fctx);
                emit_nil_ptr_check(fctx, ptr);
                llvm::Value* val = builder_.CreateLoad(to_llvm_type(ty), ptr);
                record_temp_root(fctx, e, ty, val);
                return val;
            }
            llvm::Value* v = emit_expr(node.operand.get(), fctx);
            if (node.op == TokenKind::Bang) {
                return builder_.CreateNot(v);
            }
            if (node.op == TokenKind::Minus) {
                return ty->is_float() ? builder_.CreateFNeg(v) : builder_.CreateNeg(v);
            }
            return v;
        } else if constexpr (std::is_same_v<T, BinaryExpr>) {
            if (node.op == TokenKind::AndAnd || node.op == TokenKind::OrOr) {
                llvm::Value* lhs = emit_expr(node.lhs.get(), fctx);
                llvm::BasicBlock* lhs_end_bb = builder_.GetInsertBlock();
                auto* rhs_bb = llvm::BasicBlock::Create(*ctx_, "logic.rhs", fctx.fn);
                auto* merge_bb = llvm::BasicBlock::Create(*ctx_, "logic.end", fctx.fn);

                if (node.op == TokenKind::AndAnd) {
                    builder_.CreateCondBr(lhs, rhs_bb, merge_bb);
                } else {
                    builder_.CreateCondBr(lhs, merge_bb, rhs_bb);
                }

                builder_.SetInsertPoint(rhs_bb);
                llvm::Value* rhs = emit_expr(node.rhs.get(), fctx);
                llvm::BasicBlock* rhs_end_bb = builder_.GetInsertBlock();
                builder_.CreateBr(merge_bb);

                builder_.SetInsertPoint(merge_bb);
                auto* phi = builder_.CreatePHI(bool_ty_, 2, "logic.res");
                phi->addIncoming(llvm::ConstantInt::get(bool_ty_, node.op == TokenKind::OrOr ? 1 : 0),
                                 lhs_end_bb);
                phi->addIncoming(rhs, rhs_end_bb);
                return phi;
            }

            llvm::Value* lhs = emit_expr(node.lhs.get(), fctx);
            llvm::Value* rhs = emit_expr(node.rhs.get(), fctx);
            const Type* op_ty = sema_.expr_types.at(node.lhs.get());

            if (node.op == TokenKind::Eq || node.op == TokenKind::Neq) {
                llvm::Value* eq = emit_eq_comparison(op_ty, lhs, rhs, fctx);
                return (node.op == TokenKind::Eq) ? eq : builder_.CreateNot(eq);
            }

            if (op_ty->is_float()) {
                switch (node.op) {
                case TokenKind::Plus: return builder_.CreateFAdd(lhs, rhs);
                case TokenKind::Minus: return builder_.CreateFSub(lhs, rhs);
                case TokenKind::Star: return builder_.CreateFMul(lhs, rhs);
                case TokenKind::Slash: return builder_.CreateFDiv(lhs, rhs);
                case TokenKind::Lt: return builder_.CreateFCmpOLT(lhs, rhs);
                case TokenKind::Le: return builder_.CreateFCmpOLE(lhs, rhs);
                case TokenKind::Gt: return builder_.CreateFCmpOGT(lhs, rhs);
                case TokenKind::Ge: return builder_.CreateFCmpOGE(lhs, rhs);
                default: break;
                }
            } else if (op_ty->is_string()) {
                if (node.op == TokenKind::Plus) {
                    llvm::Value* res = emit_string_concat(lhs, rhs, fctx);
                    record_temp_root(fctx, e, ty, res);
                    return res;
                }
                if (node.op == TokenKind::Lt || node.op == TokenKind::Le || node.op == TokenKind::Gt ||
                    node.op == TokenKind::Ge) {
                    return emit_string_order(node.op, lhs, rhs);
                }
            } else {
                bool is_signed = op_ty->is_signed();
                switch (node.op) {
                case TokenKind::Plus: return builder_.CreateAdd(lhs, rhs);
                case TokenKind::Minus: return builder_.CreateSub(lhs, rhs);
                case TokenKind::Star: return builder_.CreateMul(lhs, rhs);
                case TokenKind::Slash:
                case TokenKind::Percent:
                    return emit_int_div_rem(fctx, node.op, op_ty, lhs, rhs);
                case TokenKind::Amp: return builder_.CreateAnd(lhs, rhs);
                case TokenKind::Pipe: return builder_.CreateOr(lhs, rhs);
                case TokenKind::Caret: return builder_.CreateXor(lhs, rhs);
                case TokenKind::Shl:
                case TokenKind::Shr:
                    return emit_int_shift(fctx, node.op, op_ty, lhs, rhs);
                case TokenKind::Lt:
                    return is_signed ? builder_.CreateICmpSLT(lhs, rhs) : builder_.CreateICmpULT(lhs, rhs);
                case TokenKind::Le:
                    return is_signed ? builder_.CreateICmpSLE(lhs, rhs) : builder_.CreateICmpULE(lhs, rhs);
                case TokenKind::Gt:
                    return is_signed ? builder_.CreateICmpSGT(lhs, rhs) : builder_.CreateICmpUGT(lhs, rhs);
                case TokenKind::Ge:
                    return is_signed ? builder_.CreateICmpSGE(lhs, rhs) : builder_.CreateICmpUGE(lhs, rhs);
                default: break;
                }
            }
            return llvm::Constant::getNullValue(to_llvm_type(ty));
        } else if constexpr (std::is_same_v<T, CallExpr>) {
            return emit_call(node, e, fctx);
        } else if constexpr (std::is_same_v<T, FieldExpr>) {
            if (auto fvit = sema_.func_values.find(e); fvit != sema_.func_values.end()) {
                const FuncDecl* fn = fvit->second;
                llvm::Function* wrap = get_or_create_fn_wrapper(
                    fn, sema_.func_sigs.at(fn).track_caller ? site_location(fctx, e->span) : nullptr);
                return llvm::ConstantStruct::get(
                    baf_closure_ty_, {wrap, llvm::ConstantPointerNull::get(ptr_ty_)});
            }
            if (auto bmit = sema_.bound_methods.find(&node); bmit != sema_.bound_methods.end()) {
                return emit_bound_method(node, bmit->second, e, fctx);
            }
            if (auto qit = sema_.qualified_globals.find(&node); qit != sema_.qualified_globals.end()) {
                llvm::Value* gptr = globals_.at(qit->second.pkg_id).at(qit->second.name).ptr;
                llvm::Value* res = builder_.CreateLoad(to_llvm_type(ty), gptr, qit->second.name);
                record_temp_root(fctx, e, ty, res);
                return res;
            }
            const ResolvedField& rf = sema_.fields.at(&node);
            llvm::Value* res = nullptr;
            if (rf.auto_deref) {
                llvm::Value* ptr = emit_expr(node.base.get(), fctx);
                emit_nil_ptr_check(fctx, ptr);
                llvm::StructType* st_llvm = struct_llvm_types_.at(rf.struct_type);
                llvm::Value* fptr = builder_.CreateStructGEP(
                    st_llvm, ptr, static_cast<unsigned>(rf.field_index));
                res = builder_.CreateLoad(to_llvm_type(ty), fptr);
            } else if (is_gep_lvalue_base(node.base.get())) {
                llvm::Value* fptr = emit_lvalue(e, fctx);
                res = builder_.CreateLoad(to_llvm_type(ty), fptr);
            } else {
                llvm::Value* st_val = emit_expr(node.base.get(), fctx);
                res = builder_.CreateExtractValue(st_val, static_cast<unsigned>(rf.field_index));
            }
            record_temp_root(fctx, e, ty, res);
            return res;
        } else if constexpr (std::is_same_v<T, StructLitExpr>) {
            llvm::StructType* st_llvm = struct_llvm_types_.at(ty);
            const StructInfo* info = ty->struct_info;
            llvm::Value* agg = llvm::Constant::getNullValue(st_llvm);
            if (node.fields.empty()) {
                return agg;
            }
            if (!node.fields[0].name.has_value()) {
                for (size_t i = 0; i < node.fields.size(); ++i) {
                    llvm::Value* fval = emit_expr(node.fields[i].value.get(), fctx);
                    agg = builder_.CreateInsertValue(agg, fval, static_cast<unsigned>(i));
                }
            } else {
                for (const auto& f : node.fields) {
                    size_t idx = info->field_map.at(*f.name);
                    llvm::Value* fval = emit_expr(f.value.get(), fctx);
                    agg = builder_.CreateInsertValue(agg, fval, static_cast<unsigned>(idx));
                }
            }
            record_temp_root(fctx, e, ty, agg);
            return agg;
        } else if constexpr (std::is_same_v<T, SliceLitExpr>) {
            const Type* elem_ty = ty->elem;
            llvm::Constant* elem_desc = get_or_create_type_desc(elem_ty);
            llvm::Value* n = llvm::ConstantInt::get(i64_ty_, node.elems.size());
            llvm::AllocaInst* tmp = create_entry_alloca(fctx, baf_slice_ty_, "slit.tmp");
            builder_.CreateCall(slice_make_into_, {elem_desc, n, n, tmp});
            llvm::Value* s_val = builder_.CreateLoad(baf_slice_ty_, tmp);
            record_temp_root(fctx, e, ty, s_val);
            llvm::Value* data_ptr = builder_.CreateExtractValue(s_val, 0);
            llvm::Type* elem_llvm = to_llvm_type(elem_ty);
            for (size_t i = 0; i < node.elems.size(); ++i) {
                llvm::Value* ev = emit_expr(node.elems[i].get(), fctx);
                llvm::Value* ep = builder_.CreateConstInBoundsGEP1_64(elem_llvm, data_ptr, i);
                builder_.CreateStore(ev, ep);
            }
            return s_val;
        } else if constexpr (std::is_same_v<T, ArrayLitExpr>) {
            llvm::Value* agg = llvm::Constant::getNullValue(to_llvm_type(ty));
            for (size_t i = 0; i < node.elems.size(); ++i) {
                llvm::Value* ev = emit_expr(node.elems[i].get(), fctx);
                agg = builder_.CreateInsertValue(agg, ev, static_cast<unsigned>(i));
            }
            return agg;
        } else if constexpr (std::is_same_v<T, SliceConvExpr>) {
            const Type* arg_ty = sema_.expr_types.at(node.arg.get());
            llvm::Value* arg_val = emit_expr(node.arg.get(), fctx);
            if (arg_ty->is_string()) {
                llvm::AllocaInst* s_tmp = create_entry_alloca(fctx, baf_string_ty_, "bconv.s");
                llvm::AllocaInst* out_tmp = create_entry_alloca(fctx, baf_slice_ty_, "bconv.out");
                builder_.CreateStore(arg_val, s_tmp);
                llvm::Constant* u8_desc = get_or_create_type_desc(sema_.types.u8_t());
                builder_.CreateCall(bytes_from_str_into_, {s_tmp, u8_desc, out_tmp});
                llvm::Value* res = builder_.CreateLoad(baf_slice_ty_, out_tmp, "bconv.res");
                record_temp_root(fctx, e, ty, res);
                return res;
            }
            record_temp_root(fctx, e, ty, arg_val);
            return arg_val;
        } else if constexpr (std::is_same_v<T, MapLitExpr>) {
            llvm::Value* hint = llvm::ConstantInt::get(i64_ty_, node.entries.size());
            llvm::Value* m = emit_map_call(ty, &MapFuncs::make, {hint}, "mlit");
            record_temp_root(fctx, e, ty, m);
            for (const auto& entry : node.entries) {
                llvm::Value* key = emit_expr(entry.key.get(), fctx);
                llvm::Value* value = emit_expr(entry.val.get(), fctx);
                emit_map_call(ty, &MapFuncs::set, {m, key, value});
            }
            return m;
        } else if constexpr (std::is_same_v<T, NewExpr>) {
            llvm::Value* ptr = emit_local_gc_alloc(fctx, ty->elem, "new.ptr", e->span,
                                                  report_escapes_ ? std::format("new({})", ty->elem->name) : std::string{});
            record_temp_root(fctx, e, ty, ptr);
            return ptr;
        } else if constexpr (std::is_same_v<T, MakeExpr>) {
            if (ty->is_slice()) {
                llvm::Constant* elem_desc = get_or_create_type_desc(ty->elem);
                llvm::Value* len_v = to_i64(emit_expr(node.args[0].get(), fctx),
                                            sema_.expr_types.at(node.args[0].get()));
                llvm::Value* cap_v = (node.args.size() >= 2)
                                         ? to_i64(emit_expr(node.args[1].get(), fctx),
                                                  sema_.expr_types.at(node.args[1].get()))
                                         : len_v;
                llvm::AllocaInst* tmp = create_entry_alloca(fctx, baf_slice_ty_, "make.slice");
                builder_.CreateCall(slice_make_into_, {elem_desc, len_v, cap_v, tmp});
                llvm::Value* res = builder_.CreateLoad(baf_slice_ty_, tmp);
                record_temp_root(fctx, e, ty, res);
                return res;
            } else {
                llvm::Value* hint = node.args.empty() ? llvm::ConstantInt::get(i64_ty_, 0)
                                                      : to_i64(emit_expr(node.args[0].get(), fctx),
                                                               sema_.expr_types.at(node.args[0].get()));
                llvm::Value* m = emit_map_call(ty, &MapFuncs::make, {hint}, "make.map");
                record_temp_root(fctx, e, ty, m);
                return m;
            }
        } else if constexpr (std::is_same_v<T, IndexExpr>) {
            const Type* base_ty = sema_.expr_types.at(node.base.get());
            if (base_ty->is_map()) {
                llvm::Value* m = emit_expr(node.base.get(), fctx);
                llvm::Value* kv = emit_map_probe_key(base_ty, node.index.get(), fctx);
                llvm::Value* res = emit_map_get(fctx, base_ty, m, kv).first;
                record_temp_root(fctx, e, ty, res);
                return res;
            }
            if (base_ty->is_array()) {
                llvm::Value* res = builder_.CreateLoad(to_llvm_type(ty), emit_array_elem_ptr(node, fctx));
                record_temp_root(fctx, e, ty, res);
                return res;
            }
            llvm::Value* agg = emit_expr(node.base.get(), fctx);
            llvm::Value* i64_idx = to_i64(emit_expr(node.index.get(), fctx),
                                          sema_.expr_types.at(node.index.get()));
            llvm::Value* data_ptr = builder_.CreateExtractValue(agg, 0);
            llvm::Value* len_val = builder_.CreateExtractValue(agg, 1);
            emit_bounds_check(fctx, i64_idx, len_val);
            llvm::Type* elem_llvm = to_llvm_type(ty);
            llvm::Value* ep = builder_.CreateInBoundsGEP(elem_llvm, data_ptr, i64_idx);
            llvm::Value* res = builder_.CreateLoad(elem_llvm, ep);
            record_temp_root(fctx, e, ty, res);
            return res;
        } else if constexpr (std::is_same_v<T, SliceExpr>) {
            const Type* base_ty = sema_.expr_types.at(node.base.get());
            llvm::Value* agg = nullptr;
            llvm::Value* data_ptr = nullptr;
            llvm::Value* len_val = nullptr;
            if (base_ty->is_array()) {
                // The type checker allows only addressable arrays, and makes a local one escape.
                data_ptr = emit_lvalue(node.base.get(), fctx);
                len_val = llvm::ConstantInt::get(i64_ty_, base_ty->array_len);
                agg = llvm::UndefValue::get(baf_slice_ty_);
                agg = builder_.CreateInsertValue(agg, data_ptr, 0);
                agg = builder_.CreateInsertValue(agg, len_val, 1);
                agg = builder_.CreateInsertValue(agg, len_val, 2);
            } else {
                agg = emit_expr(node.base.get(), fctx);
                data_ptr = builder_.CreateExtractValue(agg, 0);
                len_val = builder_.CreateExtractValue(agg, 1);
            }
            llvm::Value* low_val = node.low
                                       ? to_i64(emit_expr(node.low.get(), fctx),
                                                sema_.expr_types.at(node.low.get()))
                                       : llvm::ConstantInt::get(i64_ty_, 0);
            llvm::Value* high_val = node.high
                                        ? to_i64(emit_expr(node.high.get(), fctx),
                                                 sema_.expr_types.at(node.high.get()))
                                        : len_val;

            if (ty->is_slice()) {
                llvm::Value* cap_val = builder_.CreateExtractValue(agg, 2);
                emit_slice_bounds_check(fctx, low_val, high_val, cap_val);
                llvm::Value* new_data = data_ptr;
                llvm::Value* new_len = builder_.CreateSub(high_val, low_val);
                llvm::Value* new_cap = builder_.CreateSub(cap_val, low_val);
                if (node.low) {
                    new_data = builder_.CreateInBoundsGEP(to_llvm_type(ty->elem), data_ptr, low_val);
                    // Avoid forming a one-past-the-end pointer when the slice has
                    // no remaining capacity: in a pointer-free array span that
                    // address is the start of the next slot, retaining an
                    // unrelated object and tripping GC verification.
                    llvm::Value* zero = llvm::ConstantInt::get(i64_ty_, 0);
                    llvm::Value* null_ptr = llvm::ConstantPointerNull::get(ptr_ty_);
                    llvm::Value* sentinel = mod_->getOrInsertGlobal("baf_empty_slice_sentinel", i8_ty_);
                    llvm::Value* empty_data = builder_.CreateSelect(
                        builder_.CreateICmpEQ(data_ptr, null_ptr), null_ptr, sentinel, "slice.empty");
                    new_data = builder_.CreateSelect(
                        builder_.CreateICmpEQ(new_cap, zero), empty_data, new_data, "slice.data");
                }
                llvm::Value* out = llvm::UndefValue::get(baf_slice_ty_);
                out = builder_.CreateInsertValue(out, new_data, 0);
                out = builder_.CreateInsertValue(out, new_len, 1);
                out = builder_.CreateInsertValue(out, new_cap, 2);
                record_temp_root(fctx, e, ty, out);
                return out;
            } else {
                emit_slice_bounds_check(fctx, low_val, high_val, len_val);
                llvm::Value* new_data = data_ptr;
                llvm::Value* new_len = builder_.CreateSub(high_val, low_val);
                if (node.low) {
                    new_data = builder_.CreateInBoundsGEP(i8_ty_, data_ptr, low_val);
                    llvm::Constant* empty_str = mod_->getGlobalVariable("__baf_empty_str", true);
                    if (empty_str == nullptr) {
                        empty_str = create_global_string("", "__baf_empty_str");
                    }
                    new_data = builder_.CreateSelect(
                        builder_.CreateICmpEQ(new_len, llvm::ConstantInt::get(i64_ty_, 0)),
                        empty_str, new_data, "str.data");
                }
                llvm::Value* out = llvm::UndefValue::get(baf_string_ty_);
                out = builder_.CreateInsertValue(out, new_data, 0);
                out = builder_.CreateInsertValue(out, new_len, 1);
                record_temp_root(fctx, e, ty, out);
                return out;
            }
        } else if constexpr (std::is_same_v<T, FuncLitExpr>) {
            return emit_func_lit(node, e, fctx);
        } else if constexpr (std::is_same_v<T, GenericInstExpr>) {
            if (auto fvit = sema_.func_values.find(e); fvit != sema_.func_values.end()) {
                const FuncDecl* fn = fvit->second;
                llvm::Function* wrap = get_or_create_fn_wrapper(
                    fn, sema_.func_sigs.at(fn).track_caller ? site_location(fctx, e->span) : nullptr);
                return llvm::ConstantStruct::get(
                    baf_closure_ty_, {wrap, llvm::ConstantPointerNull::get(ptr_ty_)});
            }
            const auto& fe = std::get<FieldExpr>(node.target->node);
            const BoundMethodInfo& bm = sema_.bound_methods.at(&fe);
            return emit_bound_method(fe, bm, e, fctx);
        } else if constexpr (std::is_same_v<T, TryExpr>) {
            const Type* op_ty = sema_.expr_types.at(node.operand.get());
            llvm::Value* val = emit_expr(node.operand.get(), fctx);
            llvm::Value* err_val = nullptr;
            if (op_ty == sema_.types.error_t()) {
                err_val = val;
            } else {
                unsigned err_idx = static_cast<unsigned>(op_ty->tuple_elems.size() - 1);
                err_val = builder_.CreateExtractValue(val, err_idx, "try.err");
            }
            llvm::Value* itab = builder_.CreateExtractValue(err_val, 0, "try.itab");
            llvm::Value* is_ok = builder_.CreateICmpEQ(
                itab, llvm::ConstantPointerNull::get(ptr_ty_), "try.ok");

            auto* ok_bb = llvm::BasicBlock::Create(*ctx_, "try.ok_bb", fctx.fn);
            auto* err_bb = llvm::BasicBlock::Create(*ctx_, "try.err_bb", fctx.fn);
            builder_.CreateCondBr(is_ok, ok_bb, err_bb);

            builder_.SetInsertPoint(err_bb);
            emit_error_return(err_val, fctx);

            builder_.SetInsertPoint(ok_bb);
            if (ty->is_void()) {
                return llvm::UndefValue::get(void_ty_);
            }
            llvm::Value* out = nullptr;
            if (op_ty->tuple_elems.size() == 2) {
                out = builder_.CreateExtractValue(val, 0, "try.val");
            } else {
                out = llvm::UndefValue::get(to_llvm_type(ty));
                for (size_t i = 0; i < op_ty->tuple_elems.size() - 1; ++i) {
                    llvm::Value* elem = builder_.CreateExtractValue(val, static_cast<unsigned>(i));
                    out = builder_.CreateInsertValue(out, elem, static_cast<unsigned>(i));
                }
            }
            record_temp_root(fctx, e, ty, out);
            return out;
        } else if constexpr (std::is_same_v<T, CatchExpr>) {
            const CatchExprInfo& info = sema_.catch_exprs.at(e);
            llvm::Value* lhs_val = emit_expr(node.lhs.get(), fctx);
            llvm::Value* err_val = nullptr;
            if (info.lhs_type == sema_.types.error_t()) {
                err_val = lhs_val;
            } else {
                unsigned err_idx = static_cast<unsigned>(info.lhs_type->tuple_elems.size() - 1);
                err_val = builder_.CreateExtractValue(lhs_val, err_idx, "catch.err");
            }
            llvm::Value* itab = builder_.CreateExtractValue(err_val, 0, "catch.itab");
            llvm::Value* is_ok = builder_.CreateICmpEQ(
                itab, llvm::ConstantPointerNull::get(ptr_ty_), "catch.ok");

            auto* ok_bb = llvm::BasicBlock::Create(*ctx_, "catch.ok_bb", fctx.fn);
            auto* fail_bb = llvm::BasicBlock::Create(*ctx_, "catch.fail_bb", fctx.fn);
            auto* merge_bb = llvm::BasicBlock::Create(*ctx_, "catch.merge", fctx.fn);
            builder_.CreateCondBr(is_ok, ok_bb, fail_bb);

            std::vector<uint64_t> saved_temps = fctx.active_temp_slots;

            builder_.SetInsertPoint(fail_bb);
            fctx.scopes.emplace_back();
            if (!info.err_binding.empty() && info.err_binding != "_") {
                VarStorage vs = alloc_local_var(fctx, info.err_binding, sema_.types.error_t(), e, e->span);
                builder_.CreateStore(err_val, get_var_addr(vs));
                sync_struct_roots(fctx, vs);
                fctx.scopes.back().emplace(info.err_binding, vs);
            }
            for (const auto& bs : node.handler->stmts) {
                if (builder_.GetInsertBlock()->hasTerminator()) {
                    break;
                }
                emit_stmt(*bs, fctx);
            }
            if (!builder_.GetInsertBlock()->hasTerminator()) {
                clear_scope_roots(fctx, fctx.scopes.back());
                if (fctx.active_temp_slots.size() > saved_temps.size()) {
                    llvm::Value* null_ptr = llvm::ConstantPointerNull::get(ptr_ty_);
                    for (size_t i = saved_temps.size(); i < fctx.active_temp_slots.size(); ++i) {
                        builder_.CreateStore(null_ptr, get_root_slot_ptr(fctx, fctx.active_temp_slots[i]));
                    }
                }
                builder_.CreateBr(merge_bb);
            }
            fctx.scopes.pop_back();

            fctx.active_temp_slots = saved_temps;
            builder_.SetInsertPoint(ok_bb);
            llvm::Value* ok_val = nullptr;
            if (!ty->is_void()) {
                if (info.lhs_type->tuple_elems.size() == 2) {
                    ok_val = builder_.CreateExtractValue(lhs_val, 0, "catch.val");
                } else {
                    ok_val = llvm::UndefValue::get(to_llvm_type(ty));
                    for (size_t i = 0; i < info.lhs_type->tuple_elems.size() - 1; ++i) {
                        llvm::Value* elem = builder_.CreateExtractValue(lhs_val, static_cast<unsigned>(i));
                        ok_val = builder_.CreateInsertValue(ok_val, elem, static_cast<unsigned>(i));
                    }
                }
            }
            builder_.CreateBr(merge_bb);

            fctx.active_temp_slots = saved_temps;
            builder_.SetInsertPoint(merge_bb);
            if (ty->is_void()) {
                return llvm::UndefValue::get(void_ty_);
            }
            record_temp_root(fctx, e, ty, ok_val);
            return ok_val;
        } else if constexpr (std::is_same_v<T, OrExpr>) {
            const OrExprInfo& info = sema_.or_exprs.at(e);
            llvm::Value* lhs_val = nullptr;
            llvm::Value* map_val = nullptr;
            llvm::Value* is_ok = nullptr;

            if (info.kind == OrKind::MapLookup) {
                const auto& idx = std::get<IndexExpr>(node.lhs->node);
                const Type* base_ty = sema_.expr_types.at(idx.base.get());
                llvm::Value* m = emit_expr(idx.base.get(), fctx);
                llvm::Value* kv = emit_map_probe_key(base_ty, idx.index.get(), fctx);
                std::tie(map_val, is_ok) = emit_map_get(fctx, base_ty, m, kv);
            } else if (info.kind == OrKind::Ptr) {
                lhs_val = emit_expr(node.lhs.get(), fctx);
                is_ok = builder_.CreateICmpNE(
                    lhs_val, llvm::ConstantPointerNull::get(ptr_ty_), "or.ok");
            } else {
                lhs_val = emit_expr(node.lhs.get(), fctx);
                if (info.lhs_type->is_bool()) {
                    is_ok = lhs_val;
                } else {
                    unsigned bool_idx = static_cast<unsigned>(info.lhs_type->tuple_elems.size() - 1);
                    is_ok = builder_.CreateExtractValue(lhs_val, bool_idx, "or.ok");
                }
            }

            auto* ok_bb = llvm::BasicBlock::Create(*ctx_, "or.ok_bb", fctx.fn);
            auto* fail_bb = llvm::BasicBlock::Create(*ctx_, "or.fail_bb", fctx.fn);
            auto* merge_bb = llvm::BasicBlock::Create(*ctx_, "or.merge", fctx.fn);
            builder_.CreateCondBr(is_ok, ok_bb, fail_bb);

            std::vector<uint64_t> saved_temps = fctx.active_temp_slots;

            builder_.SetInsertPoint(fail_bb);
            llvm::Value* fb_val = nullptr;
            llvm::BasicBlock* fail_end_bb = nullptr;
            if (node.fallback_block) {
                fctx.scopes.emplace_back();
                for (const auto& bs : node.fallback_block->stmts) {
                    if (builder_.GetInsertBlock()->hasTerminator()) {
                        break;
                    }
                    emit_stmt(*bs, fctx);
                }
                if (!builder_.GetInsertBlock()->hasTerminator()) {
                    clear_scope_roots(fctx, fctx.scopes.back());
                    if (fctx.active_temp_slots.size() > saved_temps.size()) {
                        llvm::Value* null_ptr = llvm::ConstantPointerNull::get(ptr_ty_);
                        for (size_t i = saved_temps.size(); i < fctx.active_temp_slots.size(); ++i) {
                            builder_.CreateStore(null_ptr, get_root_slot_ptr(fctx, fctx.active_temp_slots[i]));
                        }
                    }
                    builder_.CreateBr(merge_bb);
                }
                fctx.scopes.pop_back();
            } else {
                fb_val = emit_expr(node.fallback_expr.get(), fctx);
                fail_end_bb = builder_.GetInsertBlock();
                if (!fail_end_bb->hasTerminator()) {
                    if (fctx.active_temp_slots.size() > saved_temps.size()) {
                        llvm::Value* null_ptr = llvm::ConstantPointerNull::get(ptr_ty_);
                        for (size_t i = saved_temps.size(); i < fctx.active_temp_slots.size(); ++i) {
                            builder_.CreateStore(null_ptr, get_root_slot_ptr(fctx, fctx.active_temp_slots[i]));
                        }
                    }
                    builder_.CreateBr(merge_bb);
                } else {
                    fail_end_bb = nullptr;
                }
            }

            fctx.active_temp_slots = saved_temps;
            builder_.SetInsertPoint(ok_bb);
            llvm::Value* ok_val = nullptr;
            if (!ty->is_void()) {
                if (info.kind == OrKind::MapLookup) {
                    ok_val = map_val;
                } else if (info.kind == OrKind::Ptr) {
                    ok_val = lhs_val;
                } else if (info.lhs_type->is_tuple()) {
                    if (info.lhs_type->tuple_elems.size() == 2) {
                        ok_val = builder_.CreateExtractValue(lhs_val, 0, "or.val");
                    } else {
                        ok_val = llvm::UndefValue::get(to_llvm_type(ty));
                        for (size_t i = 0; i < info.lhs_type->tuple_elems.size() - 1; ++i) {
                            llvm::Value* elem = builder_.CreateExtractValue(lhs_val, static_cast<unsigned>(i));
                            ok_val = builder_.CreateInsertValue(ok_val, elem, static_cast<unsigned>(i));
                        }
                    }
                }
            }
            llvm::BasicBlock* ok_end_bb = builder_.GetInsertBlock();
            builder_.CreateBr(merge_bb);

            fctx.active_temp_slots = saved_temps;
            builder_.SetInsertPoint(merge_bb);
            if (ty->is_void()) {
                return llvm::UndefValue::get(void_ty_);
            }
            if (fail_end_bb == nullptr) {
                record_temp_root(fctx, e, ty, ok_val);
                return ok_val;
            }
            llvm::PHINode* phi = builder_.CreatePHI(to_llvm_type(ty), 2, "or.phi");
            phi->addIncoming(ok_val, ok_end_bb);
            phi->addIncoming(fb_val, fail_end_bb);
            record_temp_root(fctx, e, ty, phi);
            return phi;
        }
        return nullptr;
    }, e->node);
}

} // namespace baf_lang::codegen_detail
