#include "codegen/llvm_codegen_internal.hpp"

namespace baf_lang::codegen_detail {

namespace {

using Wide = __int128;

Wide min_of_int(const Type* ty) {
    if (!ty->is_signed()) return 0;
    return -(static_cast<Wide>(1) << (ty->bit_width() - 1));
}

Wide max_of_int(const Type* ty) {
    if (ty->is_signed()) return (static_cast<Wide>(1) << (ty->bit_width() - 1)) - 1;
    return (static_cast<Wide>(1) << ty->bit_width()) - 1;
}

} // namespace

llvm::AllocaInst* CodegenImpl::create_fn_entry_alloca(llvm::Function* fn, llvm::Type* ty, const std::string& name) {
    llvm::BasicBlock& entry = fn->getEntryBlock();
    llvm::IRBuilder<> tmp = entry.empty() ? llvm::IRBuilder<>(&entry) : llvm::IRBuilder<>(&entry, entry.begin());
    return tmp.CreateAlloca(ty, nullptr, name);
}

// A payload moves between its own representation and an enum's slots through an
// array of 8-byte words. No collection can happen while the pointers are only there.

llvm::Value* CodegenImpl::emit_enum_construct(const CallExpr& call, const Expr* call_expr, FuncCtx& fctx) {
    const ResolvedCall& rc = sema_.calls.at(&call);
    const Type* enum_ty = rc.conversion_target;
    const EnumInfo& info = *enum_ty->enum_info;
    const EnumVariantInfo& variant = info.variants[rc.iface_method_index];
    llvm::Value* payload = emit_expr(call.args[0].get(), fctx);

    llvm::Value* value = llvm::Constant::getNullValue(struct_llvm_types_.at(enum_ty));
    value = builder_.CreateInsertValue(
        value, llvm::ConstantInt::get(to_llvm_type(info.backing), variant.u64_val), 0, "enum.tag");
    const std::vector<bool> words = sema_detail::payload_words(variant.payload);
    if (!words.empty()) {
        auto* words_ty = llvm::ArrayType::get(i64_ty_, words.size());
        llvm::AllocaInst* buf = create_entry_alloca(fctx, words_ty, "enum.words");
        builder_.CreateStore(llvm::Constant::getNullValue(words_ty), buf);
        builder_.CreateStore(payload, buf);
        unsigned ptr_slot = 1;
        auto scalar_slot = static_cast<unsigned>(1 + info.ptr_slots);
        for (size_t w = 0; w < words.size(); ++w) {
            llvm::Value* addr = builder_.CreateConstInBoundsGEP2_64(words_ty, buf, 0, w);
            if (words[w]) {
                value = builder_.CreateInsertValue(value, builder_.CreateLoad(ptr_ty_, addr), ptr_slot++);
            } else {
                value = builder_.CreateInsertValue(value, builder_.CreateLoad(i64_ty_, addr), scalar_slot++);
            }
        }
    }
    record_temp_root(fctx, call_expr, enum_ty, value);
    return value;
}

void CodegenImpl::set_payload_slots(const ConstVal& payload, const EnumInfo& info,
                                    std::vector<llvm::Constant*>& slots) {
    const std::vector<bool> words = sema_detail::payload_words(payload.type);
    const llvm::DataLayout& layout = mod_->getDataLayout();
    // What each word holds: an address, or the bits of smaller values.
    std::vector<llvm::Constant*> addresses(words.size(), nullptr);
    std::vector<uint64_t> bits(words.size(), 0);
    const auto split = [&](auto& self, llvm::Constant* value, uint64_t offset) -> void {
        llvm::Type* type = value->getType();
        if (value->isNullValue()) return;
        if (type->isPointerTy()) {
            addresses.at(offset / 8) = value;
        } else if (type->isStructTy() || type->isArrayTy()) {
            const unsigned count = type->isStructTy() ? type->getStructNumElements()
                                                      : static_cast<unsigned>(type->getArrayNumElements());
            for (unsigned i = 0; i < count; ++i) {
                const uint64_t at =
                    type->isStructTy()
                        ? layout.getStructLayout(llvm::cast<llvm::StructType>(type))->getElementOffset(i).getFixedValue()
                        : i * layout.getTypeAllocSize(type->getArrayElementType()).getFixedValue();
                self(self, value->getAggregateElement(i), offset + at);
            }
        } else {
            const auto* number = llvm::dyn_cast<llvm::ConstantFP>(value);
            const llvm::APInt raw =
                number != nullptr ? number->getValueAPF().bitcastToAPInt() : llvm::cast<llvm::ConstantInt>(value)->getValue();
            // By bytes, since a packed struct can put a value across two words.
            const uint64_t size = (raw.getBitWidth() + 7) / 8;
            for (uint64_t i = 0; i < size; ++i) {
                bits.at((offset + i) / 8) |= (raw.getZExtValue() >> (8 * i) & 0xff) << ((offset + i) % 8 * 8);
            }
        }
    };
    split(split, emit_const_val(payload), 0);
    size_t ptr_slot = 1;
    size_t scalar_slot = 1 + info.ptr_slots;
    for (size_t w = 0; w < words.size(); ++w) {
        llvm::Constant* address = addresses[w];
        if (words[w]) {
            slots.at(ptr_slot++) = address != nullptr ? address : llvm::ConstantPointerNull::get(ptr_ty_);
        } else {
            // The word of a function or a method table is an address too.
            slots.at(scalar_slot++) = address != nullptr ? llvm::ConstantExpr::getPtrToInt(address, i64_ty_)
                                                         : llvm::ConstantInt::get(i64_ty_, bits[w]);
        }
    }
}

llvm::Value* CodegenImpl::emit_enum_payload(llvm::Value* value, const Type* enum_ty, size_t index, FuncCtx& fctx) {
    return emit_enum_payload_fn(value, enum_ty, index, fctx.fn);
}

llvm::Value* CodegenImpl::emit_enum_payload_fn(llvm::Value* value, const Type* enum_ty, size_t index, llvm::Function* fn) {
    const EnumInfo& info = *enum_ty->enum_info;
    const Type* payload_ty = info.variants[index].payload;
    const std::vector<bool> words = sema_detail::payload_words(payload_ty);
    if (words.empty()) {
        return llvm::Constant::getNullValue(to_llvm_type(payload_ty));
    }
    auto* words_ty = llvm::ArrayType::get(i64_ty_, words.size());
    llvm::AllocaInst* buf = create_fn_entry_alloca(fn, words_ty, "enum.words");
    unsigned ptr_slot = 1;
    auto scalar_slot = static_cast<unsigned>(1 + info.ptr_slots);
    for (size_t w = 0; w < words.size(); ++w) {
        llvm::Value* addr = builder_.CreateConstInBoundsGEP2_64(words_ty, buf, 0, w);
        builder_.CreateStore(builder_.CreateExtractValue(value, words[w] ? ptr_slot++ : scalar_slot++), addr);
    }
    return builder_.CreateLoad(to_llvm_type(payload_ty), buf, "enum.payload");
}

llvm::Value* CodegenImpl::emit_enum_name(llvm::Value* value, const Type* enum_ty, llvm::Function* fn) {
    const EnumInfo& info = *enum_ty->enum_info;
    auto make_str_const = [&](std::string_view text) -> llvm::Constant* {
        llvm::Constant* data = text.empty()
                                   ? llvm::ConstantPointerNull::get(ptr_ty_)
                                   : create_global_string(text, "__baf_enum_name");
        return llvm::ConstantStruct::get(baf_string_ty_, {data, llvm::ConstantInt::get(i64_ty_, text.size())});
    };
    llvm::Constant* empty = make_str_const("");
    if (info.variants.empty()) {
        return empty;
    }
    llvm::Value* tag = info.has_payloads ? builder_.CreateExtractValue(value, 0, "enum.tag") : value;
    auto* tag_int_ty = llvm::cast<llvm::IntegerType>(tag->getType());
    const bool is_signed = !info.has_payloads && enum_ty->is_signed();

    auto* def_bb = llvm::BasicBlock::Create(*ctx_, "enum.name.def", fn);
    auto* end_bb = llvm::BasicBlock::Create(*ctx_, "enum.name.end", fn);
    auto* sw = builder_.CreateSwitch(tag, def_bb, static_cast<unsigned>(info.variants.size()));

    builder_.SetInsertPoint(def_bb);
    builder_.CreateBr(end_bb);

    std::vector<std::pair<llvm::BasicBlock*, llvm::Constant*>> incoming;
    incoming.emplace_back(def_bb, empty);
    for (const auto& v : info.variants) {
        auto* cbb = llvm::BasicBlock::Create(*ctx_, "enum.name.case", fn);
        llvm::ConstantInt* case_val =
            is_signed ? llvm::ConstantInt::getSigned(tag_int_ty, v.i64_val)
                      : llvm::ConstantInt::get(tag_int_ty, v.u64_val);
        sw->addCase(case_val, cbb);
        builder_.SetInsertPoint(cbb);
        builder_.CreateBr(end_bb);
        incoming.emplace_back(cbb, make_str_const(v.name));
    }

    builder_.SetInsertPoint(end_bb);
    auto* phi = builder_.CreatePHI(baf_string_ty_, static_cast<unsigned>(incoming.size()), "enum.name");
    for (const auto& [bb, val] : incoming) {
        phi->addIncoming(val, bb);
    }
    return phi;
}

llvm::Value* CodegenImpl::emit_enum_from(llvm::Value* src, const Type* src_ty, const Type* enum_ty, llvm::Function* fn) {
    const EnumInfo& info = *enum_ty->enum_info;
    auto* back_ty = llvm::cast<llvm::IntegerType>(to_llvm_type(enum_ty));
    llvm::Type* res_ty = llvm::StructType::get(*ctx_, {back_ty, bool_ty_});
    auto* src_int_ty = llvm::cast<llvm::IntegerType>(src->getType());
    const Wide lo = min_of_int(src_ty);
    const Wide hi = max_of_int(src_ty);
    const bool enum_signed = enum_ty->is_signed();

    auto* def_bb = llvm::BasicBlock::Create(*ctx_, "enum.from.miss", fn);
    auto* end_bb = llvm::BasicBlock::Create(*ctx_, "enum.from.end", fn);
    auto* sw = builder_.CreateSwitch(src, def_bb, static_cast<unsigned>(info.variants.size()));

    builder_.SetInsertPoint(def_bb);
    builder_.CreateBr(end_bb);

    std::vector<std::pair<llvm::BasicBlock*, llvm::Constant*>> incoming;
    incoming.emplace_back(def_bb, llvm::ConstantStruct::get(
                                      llvm::cast<llvm::StructType>(res_ty),
                                      {llvm::ConstantInt::get(back_ty, 0), llvm::ConstantInt::getFalse(bool_ty_)}));

    for (const auto& v : info.variants) {
        const Wide val = enum_signed ? static_cast<Wide>(v.i64_val) : static_cast<Wide>(v.u64_val);
        if (val < lo || val > hi) continue;
        auto* cbb = llvm::BasicBlock::Create(*ctx_, "enum.from.hit", fn);
        llvm::ConstantInt* case_val =
            src_ty->is_signed() ? llvm::ConstantInt::getSigned(src_int_ty, static_cast<int64_t>(val))
                                : llvm::ConstantInt::get(src_int_ty, static_cast<uint64_t>(val));
        sw->addCase(case_val, cbb);
        llvm::ConstantInt* enum_val =
            enum_signed ? llvm::ConstantInt::getSigned(back_ty, v.i64_val)
                        : llvm::ConstantInt::get(back_ty, v.u64_val);
        builder_.SetInsertPoint(cbb);
        builder_.CreateBr(end_bb);
        incoming.emplace_back(cbb, llvm::ConstantStruct::get(
                                       llvm::cast<llvm::StructType>(res_ty),
                                       {enum_val, llvm::ConstantInt::getTrue(bool_ty_)}));
    }

    builder_.SetInsertPoint(end_bb);
    auto* phi = builder_.CreatePHI(res_ty, static_cast<unsigned>(incoming.size()), "enum.from");
    for (const auto& [bb, val] : incoming) {
        phi->addIncoming(val, bb);
    }
    return phi;
}

llvm::Value* CodegenImpl::emit_map_key_hash(llvm::Value* key, llvm::Value* seed, const Type* key_ty,
                                            llvm::Function* fn) {
    auto fold_u64 = [&](llvm::Value* a, llvm::Value* b) -> llvm::Value* {
        llvm::Type* wide = builder_.getInt128Ty();
        llvm::Value* p = builder_.CreateMul(builder_.CreateZExt(a, wide), builder_.CreateZExt(b, wide));
        llvm::Value* lo = builder_.CreateTrunc(p, i64_ty_);
        llvm::Value* hi = builder_.CreateTrunc(builder_.CreateLShr(p, 64), i64_ty_);
        return builder_.CreateXor(lo, hi);
    };
    llvm::Constant* c1 = llvm::ConstantInt::get(i64_ty_, 0x9e3779b97f4a7c15ULL);
    llvm::Constant* c2 = llvm::ConstantInt::get(i64_ty_, 0xbf58476d1ce4e5b9ULL);

    if (key_ty->is_payload_enum()) {
        const EnumInfo& info = *key_ty->enum_info;
        llvm::Value* tag = builder_.CreateExtractValue(key, 0, "enum.ktag");
        llvm::Value* h0 = fold_u64(builder_.CreateXor(builder_.CreateZExt(tag, i64_ty_), seed), c1);
        auto* tag_int_ty = llvm::cast<llvm::IntegerType>(tag->getType());
        auto* def_bb = llvm::BasicBlock::Create(*ctx_, "enum.hash.def", fn);
        auto* end_bb = llvm::BasicBlock::Create(*ctx_, "enum.hash.end", fn);
        auto* sw = builder_.CreateSwitch(tag, def_bb, static_cast<unsigned>(info.variants.size()));

        builder_.SetInsertPoint(def_bb);
        builder_.CreateBr(end_bb);
        std::vector<std::pair<llvm::BasicBlock*, llvm::Value*>> incoming;
        incoming.emplace_back(def_bb, h0);

        for (size_t i = 0; i < info.variants.size(); ++i) {
            const EnumVariantInfo& v = info.variants[i];
            auto* cbb = llvm::BasicBlock::Create(*ctx_, "enum.hash.case", fn);
            sw->addCase(llvm::ConstantInt::get(tag_int_ty, v.u64_val), cbb);
            builder_.SetInsertPoint(cbb);
            if (v.payload == nullptr) {
                builder_.CreateBr(end_bb);
                incoming.emplace_back(cbb, h0);
            } else {
                llvm::Value* payload = emit_enum_payload_fn(key, key_ty, i, fn);
                llvm::Value* hv = emit_map_key_hash(payload, h0, v.payload, fn);
                llvm::BasicBlock* done_bb = builder_.GetInsertBlock();
                builder_.CreateBr(end_bb);
                incoming.emplace_back(done_bb, hv);
            }
        }
        builder_.SetInsertPoint(end_bb);
        auto* phi = builder_.CreatePHI(i64_ty_, static_cast<unsigned>(incoming.size()), "enum.hash");
        for (const auto& [bb, val] : incoming) {
            phi->addIncoming(val, bb);
        }
        return phi;
    }
    if (key_ty->is_array()) {
        if (key_ty->array_len == 0) {
            return fold_u64(seed, c1);
        }
        llvm::Type* arr_ty = to_llvm_type(key_ty);
        llvm::AllocaInst* buf = create_fn_entry_alloca(fn, arr_ty, "arr.hbuf");
        builder_.CreateStore(key, buf);
        llvm::BasicBlock* pre_bb = builder_.GetInsertBlock();
        auto* cond_bb = llvm::BasicBlock::Create(*ctx_, "arr.hash.cond", fn);
        auto* body_bb = llvm::BasicBlock::Create(*ctx_, "arr.hash.body", fn);
        auto* done_bb = llvm::BasicBlock::Create(*ctx_, "arr.hash.done", fn);
        builder_.CreateBr(cond_bb);

        builder_.SetInsertPoint(cond_bb);
        auto* idx = builder_.CreatePHI(i64_ty_, 2, "arr.hash.i");
        auto* acc = builder_.CreatePHI(i64_ty_, 2, "arr.hash.h");
        idx->addIncoming(llvm::ConstantInt::get(i64_ty_, 0), pre_bb);
        acc->addIncoming(seed, pre_bb);
        builder_.CreateCondBr(
            builder_.CreateICmpULT(idx, llvm::ConstantInt::get(i64_ty_, key_ty->array_len)), body_bb, done_bb);

        builder_.SetInsertPoint(body_bb);
        llvm::Value* elem_ptr = builder_.CreateInBoundsGEP(arr_ty, buf, {llvm::ConstantInt::get(i64_ty_, 0), idx});
        llvm::Value* elem_val = builder_.CreateLoad(to_llvm_type(key_ty->elem), elem_ptr, "arr.hash.el");
        llvm::Value* next_acc = emit_map_key_hash(elem_val, acc, key_ty->elem, fn);
        llvm::BasicBlock* body_done_bb = builder_.GetInsertBlock();
        llvm::Value* next_idx = builder_.CreateAdd(idx, llvm::ConstantInt::get(i64_ty_, 1));
        idx->addIncoming(next_idx, body_done_bb);
        acc->addIncoming(next_acc, body_done_bb);
        builder_.CreateBr(cond_bb);

        builder_.SetInsertPoint(done_bb);
        return acc;
    }
    if (key_ty->is_string()) {
        llvm::Value* data = builder_.CreateExtractValue(key, 0);
        llvm::Value* len = builder_.CreateExtractValue(key, 1);
        llvm::BasicBlock* pre_bb = builder_.GetInsertBlock();
        auto* cond_bb = llvm::BasicBlock::Create(*ctx_, "str.hash.cond", fn);
        auto* body_bb = llvm::BasicBlock::Create(*ctx_, "str.hash.body", fn);
        auto* done_bb = llvm::BasicBlock::Create(*ctx_, "str.hash.done", fn);
        builder_.CreateBr(cond_bb);

        builder_.SetInsertPoint(cond_bb);
        auto* idx = builder_.CreatePHI(i64_ty_, 2, "str.hash.i");
        auto* acc = builder_.CreatePHI(i64_ty_, 2, "str.hash.h");
        idx->addIncoming(llvm::ConstantInt::get(i64_ty_, 0), pre_bb);
        acc->addIncoming(seed, pre_bb);
        builder_.CreateCondBr(builder_.CreateICmpSLT(idx, len), body_bb, done_bb);

        builder_.SetInsertPoint(body_bb);
        llvm::Value* byte_ptr = builder_.CreateInBoundsGEP(i8_ty_, data, idx);
        llvm::Value* byte_val = builder_.CreateZExt(builder_.CreateLoad(i8_ty_, byte_ptr), i64_ty_);
        llvm::Value* next_acc = builder_.CreateMul(
            builder_.CreateXor(acc, byte_val), llvm::ConstantInt::get(i64_ty_, 0x100000001b3ULL));
        llvm::Value* next_idx = builder_.CreateAdd(idx, llvm::ConstantInt::get(i64_ty_, 1));
        idx->addIncoming(next_idx, body_bb);
        acc->addIncoming(next_acc, body_bb);
        builder_.CreateBr(cond_bb);

        builder_.SetInsertPoint(done_bb);
        return fold_u64(builder_.CreateXor(acc, len), builder_.CreateXor(seed, c2));
    }
    llvm::Value* bits = nullptr;
    if (key_ty->is_pointer()) {
        bits = builder_.CreatePtrToInt(key, i64_ty_);
    } else if (key_ty->is_float()) {
        llvm::Value* raw = builder_.CreateBitCast(key, builder_.getIntNTy(key->getType()->getScalarSizeInBits()));
        bits = builder_.CreateZExt(raw, i64_ty_);
    } else {
        bits = builder_.CreateZExt(key, i64_ty_);
    }
    return fold_u64(builder_.CreateXor(bits, seed), c2);
}

llvm::Value* CodegenImpl::emit_map_key_eq(llvm::Value* lhs, llvm::Value* rhs, const Type* key_ty,
                                          llvm::Function* fn) {
    if (key_ty->is_float()) {
        llvm::Type* int_ty = builder_.getIntNTy(lhs->getType()->getScalarSizeInBits());
        return builder_.CreateICmpEQ(builder_.CreateBitCast(lhs, int_ty), builder_.CreateBitCast(rhs, int_ty));
    }
    if (key_ty->is_string()) {
        return emit_value_eq(key_ty, lhs, rhs, fn);
    }
    if (key_ty->is_array()) {
        if (key_ty->array_len == 0) {
            return llvm::ConstantInt::getTrue(bool_ty_);
        }
        auto is_plain_int_bytes = [](auto& self, const Type* t) -> bool {
            if (t == nullptr) return false;
            if (t->is_plain_integer()) return true;
            return t->is_array() && self(self, t->elem);
        };
        llvm::Type* arr_ty = to_llvm_type(key_ty);
        llvm::AllocaInst* lhs_buf = create_fn_entry_alloca(fn, arr_ty, "arr.keq.lbuf");
        llvm::AllocaInst* rhs_buf = create_fn_entry_alloca(fn, arr_ty, "arr.keq.rbuf");
        builder_.CreateStore(lhs, lhs_buf);
        builder_.CreateStore(rhs, rhs_buf);
        if (is_plain_int_bytes(is_plain_int_bytes, key_ty->elem)) {
            uint64_t bytes = mod_->getDataLayout().getTypeAllocSize(arr_ty);
            llvm::Value* mc = builder_.CreateCall(rt_memcmp_, {lhs_buf, rhs_buf, llvm::ConstantInt::get(i64_ty_, bytes)});
            return builder_.CreateICmpEQ(mc, llvm::ConstantInt::get(i32_ty_, 0));
        }
        llvm::BasicBlock* pre_bb = builder_.GetInsertBlock();
        auto* cond_bb = llvm::BasicBlock::Create(*ctx_, "arr.keq.cond", fn);
        auto* body_bb = llvm::BasicBlock::Create(*ctx_, "arr.keq.body", fn);
        auto* inc_bb = llvm::BasicBlock::Create(*ctx_, "arr.keq.inc", fn);
        auto* eq_true_bb = llvm::BasicBlock::Create(*ctx_, "arr.keq.true", fn);
        auto* end_bb = llvm::BasicBlock::Create(*ctx_, "arr.keq.end", fn);
        builder_.CreateBr(cond_bb);

        builder_.SetInsertPoint(cond_bb);
        auto* idx = builder_.CreatePHI(i64_ty_, 2, "arr.keq.i");
        idx->addIncoming(llvm::ConstantInt::get(i64_ty_, 0), pre_bb);
        builder_.CreateCondBr(
            builder_.CreateICmpULT(idx, llvm::ConstantInt::get(i64_ty_, key_ty->array_len)), body_bb, eq_true_bb);

        builder_.SetInsertPoint(body_bb);
        llvm::Value* zero = llvm::ConstantInt::get(i64_ty_, 0);
        llvm::Value* lp = builder_.CreateInBoundsGEP(arr_ty, lhs_buf, {zero, idx});
        llvm::Value* rp = builder_.CreateInBoundsGEP(arr_ty, rhs_buf, {zero, idx});
        llvm::Type* elem_llvm = to_llvm_type(key_ty->elem);
        llvm::Value* lv = builder_.CreateLoad(elem_llvm, lp, "arr.keq.l");
        llvm::Value* rv = builder_.CreateLoad(elem_llvm, rp, "arr.keq.r");
        llvm::Value* elem_eq = emit_map_key_eq(lv, rv, key_ty->elem, fn);
        llvm::BasicBlock* elem_done_bb = builder_.GetInsertBlock();
        builder_.CreateCondBr(elem_eq, inc_bb, end_bb);

        builder_.SetInsertPoint(inc_bb);
        llvm::Value* next_idx = builder_.CreateAdd(idx, llvm::ConstantInt::get(i64_ty_, 1));
        idx->addIncoming(next_idx, inc_bb);
        builder_.CreateBr(cond_bb);

        builder_.SetInsertPoint(eq_true_bb);
        builder_.CreateBr(end_bb);

        builder_.SetInsertPoint(end_bb);
        auto* phi = builder_.CreatePHI(bool_ty_, 2, "arr.keq");
        phi->addIncoming(llvm::ConstantInt::getFalse(bool_ty_), elem_done_bb);
        phi->addIncoming(llvm::ConstantInt::getTrue(bool_ty_), eq_true_bb);
        return phi;
    }
    if (key_ty->is_payload_enum()) {
        const EnumInfo& info = *key_ty->enum_info;
        llvm::Value* ltag = builder_.CreateExtractValue(lhs, 0, "enum.lktag");
        llvm::Value* rtag = builder_.CreateExtractValue(rhs, 0, "enum.rktag");
        llvm::Value* tags_eq = builder_.CreateICmpEQ(ltag, rtag);
        auto* match_bb = llvm::BasicBlock::Create(*ctx_, "enum.keq.match", fn);
        auto* end_bb = llvm::BasicBlock::Create(*ctx_, "enum.keq.end", fn);
        llvm::BasicBlock* entry_bb = builder_.GetInsertBlock();
        builder_.CreateCondBr(tags_eq, match_bb, end_bb);

        builder_.SetInsertPoint(match_bb);
        auto* def_bb = llvm::BasicBlock::Create(*ctx_, "enum.keq.def", fn);
        auto* sw = builder_.CreateSwitch(ltag, def_bb, static_cast<unsigned>(info.variants.size()));
        auto* tag_int_ty = llvm::cast<llvm::IntegerType>(ltag->getType());
        std::vector<std::pair<llvm::BasicBlock*, llvm::Value*>> incoming;
        incoming.emplace_back(entry_bb, llvm::ConstantInt::getFalse(bool_ty_));

        builder_.SetInsertPoint(def_bb);
        builder_.CreateBr(end_bb);
        incoming.emplace_back(def_bb, llvm::ConstantInt::getFalse(bool_ty_));

        for (size_t i = 0; i < info.variants.size(); ++i) {
            const EnumVariantInfo& v = info.variants[i];
            auto* cbb = llvm::BasicBlock::Create(*ctx_, "enum.keq.case", fn);
            sw->addCase(llvm::ConstantInt::get(tag_int_ty, v.u64_val), cbb);
            builder_.SetInsertPoint(cbb);
            if (v.payload == nullptr) {
                builder_.CreateBr(end_bb);
                incoming.emplace_back(cbb, llvm::ConstantInt::getTrue(bool_ty_));
            } else {
                llvm::Value* lp = emit_enum_payload_fn(lhs, key_ty, i, fn);
                llvm::Value* rp = emit_enum_payload_fn(rhs, key_ty, i, fn);
                llvm::Value* eq = emit_map_key_eq(lp, rp, v.payload, fn);
                llvm::BasicBlock* done_bb = builder_.GetInsertBlock();
                builder_.CreateBr(end_bb);
                incoming.emplace_back(done_bb, eq);
            }
        }
        builder_.SetInsertPoint(end_bb);
        auto* phi = builder_.CreatePHI(bool_ty_, static_cast<unsigned>(incoming.size()), "enum.keq");
        for (const auto& [bb, val] : incoming) {
            phi->addIncoming(val, bb);
        }
        return phi;
    }
    return builder_.CreateICmpEQ(lhs, rhs);
}

} // namespace baf_lang::codegen_detail
