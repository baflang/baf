#include "codegen/llvm_codegen_internal.hpp"

#include <llvm/IR/InlineAsm.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/IR/IntrinsicsAArch64.h>
#include <llvm/IR/IntrinsicsX86.h>

namespace baf_lang::codegen_detail {

CodegenImpl::CallReceiver CodegenImpl::call_receiver(const CallExpr& call, const ResolvedCall& rc) const {
    if (rc.kind == ResolvedCall::Kind::ClosureCall) {
        return {call.callee.get(), sema_.expr_types.at(call.callee.get())};
    }
    if (rc.kind != ResolvedCall::Kind::InterfaceCall && rc.kind != ResolvedCall::Kind::Method) {
        return {};
    }
    const Expr* callee = call.callee.get();
    if (const auto* generic = std::get_if<GenericInstExpr>(&callee->node)) {
        callee = generic->target.get();
    }
    const Expr* base = std::get<FieldExpr>(callee->node).base.get();
    const Type* type = rc.kind == ResolvedCall::Kind::Method
                           ? sema_.func_sigs.at(rc.func).receiver_type
                           : sema_.expr_types.at(base);
    return {base, type};
}

llvm::Value* CodegenImpl::emit_call_receiver(CallReceiver receiver, const ResolvedCall& rc, FuncCtx& fctx) {
    if (rc.receiver_auto_addr) {
        return emit_lvalue(receiver.expr, fctx);
    }
    llvm::Value* value = emit_expr(receiver.expr, fctx);
    if (rc.receiver_auto_deref) {
        emit_nil_ptr_check(fctx, value);
        return builder_.CreateLoad(to_llvm_type(receiver.type), value);
    }
    return value;
}

const std::vector<const Type*>& CodegenImpl::call_params(const ResolvedCall& rc, CallReceiver receiver) const {
    if (rc.kind == ResolvedCall::Kind::ClosureCall) {
        return receiver.type->func_params;
    }
    if (rc.kind == ResolvedCall::Kind::InterfaceCall) {
        return rc.iface_type->interface_info->methods[rc.iface_method_index].params;
    }
    return sema_.func_sigs.at(rc.func).params;
}

llvm::Value* CodegenImpl::emit_error_message(llvm::Value* itab, llvm::Value* data) {
    llvm::Value* fn_slot = builder_.CreateConstInBoundsGEP1_64(ptr_ty_, itab, 1, "error.fn_slot");
    llvm::Value* fn_ptr = builder_.CreateLoad(ptr_ty_, fn_slot, "error.fn");
    auto* fty = llvm::FunctionType::get(baf_string_ty_, {ptr_ty_}, false);
    return builder_.CreateCall(fty, fn_ptr, {data}, "error.message");
}

// Returns the value of a size_of or align_of call, or null for any other call.
llvm::Constant* CodegenImpl::emit_layout_query(const ResolvedCall& rc) const {
    const bool size = rc.kind == ResolvedCall::Kind::IntrinsicSizeOf;
    if (!size && rc.kind != ResolvedCall::Kind::IntrinsicAlignOf) {
        return nullptr;
    }
    const llvm::DataLayout& layout = mod_->getDataLayout();
    llvm::Type* type = to_llvm_type(sema_.func_sigs.at(rc.func).type_args[0]);
    return llvm::ConstantInt::get(i64_ty_, size ? layout.getTypeAllocSize(type).getFixedValue()
                                                : layout.getABITypeAlign(type).value());
}

namespace {

llvm::AtomicOrdering to_llvm_ordering(const ConstVal& order) {
    switch (static_cast<AtomicOrdering>(order.i64_val)) {
    case AtomicOrdering::Relaxed: return llvm::AtomicOrdering::Monotonic;
    case AtomicOrdering::Acquire: return llvm::AtomicOrdering::Acquire;
    case AtomicOrdering::Release: return llvm::AtomicOrdering::Release;
    case AtomicOrdering::AcquireRelease: return llvm::AtomicOrdering::AcquireRelease;
    case AtomicOrdering::SequentiallyConsistent: break;
    }
    return llvm::AtomicOrdering::SequentiallyConsistent;
}

} // namespace

// Returns the address of the word at a constant byte offset from the thread pointer.
llvm::Value* CodegenImpl::thread_word_ptr(llvm::Value* offset) {
    if (mod_->getTargetTriple().getArch() == llvm::Triple::aarch64) {
        // A task can go on on another thread after a context switch. LLVM would
        // keep the result of llvm.thread.pointer across that.
        auto* type = llvm::FunctionType::get(ptr_ty_, false);
        llvm::Value* base = builder_.CreateCall(llvm::InlineAsm::get(type, "mrs $0, tpidr_el0", "=r", true));
        return builder_.CreateGEP(i8_ty_, base, offset);
    }
    constexpr unsigned fs_address_space = 257;
    return builder_.CreateIntToPtr(offset, llvm::PointerType::get(*ctx_, fs_address_space));
}

// Emits an operation of std/simd. A V128 is a struct that wraps a vector of
// bytes; operations on wider lanes see the same bits as another vector type.
llvm::Value* CodegenImpl::emit_simd(const FuncDecl& func, llvm::ArrayRef<llvm::Value*> args, SourceSpan span) {
    const std::string_view name = func.name;
    llvm::Type* result = to_llvm_type(sema_.func_sigs.at(&func).return_type);
    namespace Intr = llvm::Intrinsic;
    auto* v8 = llvm::FixedVectorType::get(i8_ty_, 16);
    auto* v32 = llvm::FixedVectorType::get(i32_ty_, 4);
    auto* v64 = llvm::FixedVectorType::get(i64_ty_, 2);
    const auto vec = [&](size_t i, llvm::Type* type) -> llvm::Value* {
        return builder_.CreateBitCast(builder_.CreateExtractValue(args[i], 0), type);
    };
    const auto wrap = [&](llvm::Value* value) -> llvm::Value* {
        auto* type = llvm::cast<llvm::StructType>(result);
        return builder_.CreateInsertValue(llvm::PoisonValue::get(type), builder_.CreateBitCast(value, v8), 0);
    };
    const auto constant = [&](size_t i) -> uint64_t {
        if (const auto* value = llvm::dyn_cast<llvm::ConstantInt>(args[i])) return value->getZExtValue();
        diag_.report_error(span, std::format("argument {} of 'simd.{}' must be a constant", i + 1, name));
        return 0;
    };
    const auto pointer = [&](size_t i) { return builder_.CreateIntToPtr(args[i], ptr_ty_); };
    const auto call = [&](Intr::ID id, llvm::ArrayRef<llvm::Value*> values) {
        return wrap(builder_.CreateCall(Intr::getOrInsertDeclaration(mod_.get(), id), values));
    };
    // Bytes of `low` then `high`, starting at byte `from`.
    const auto window = [&](llvm::Value* low, llvm::Value* high, uint64_t from) {
        llvm::SmallVector<int, 16> mask;
        for (int i = 0; i < 16; ++i) mask.push_back(static_cast<int>(from) + i);
        return wrap(builder_.CreateShuffleVector(low, high, mask));
    };
    llvm::Value* zero = llvm::Constant::getNullValue(v8);

    if (name == "load") return wrap(builder_.CreateAlignedLoad(v8, pointer(0), llvm::Align(1)));
    if (name == "store") {
        builder_.CreateAlignedStore(vec(1, v8), pointer(0), llvm::Align(1));
        return llvm::UndefValue::get(void_ty_);
    }
    if (name == "splat8") return wrap(builder_.CreateVectorSplat(16, args[0]));
    if (name == "from_u64") {
        llvm::Value* out = builder_.CreateInsertElement(llvm::PoisonValue::get(v64), args[0], uint64_t{0});
        return wrap(builder_.CreateInsertElement(out, args[1], uint64_t{1}));
    }
    if (name == "low64") return builder_.CreateExtractElement(vec(0, v64), uint64_t{0});
    if (name == "high64") return builder_.CreateExtractElement(vec(0, v64), uint64_t{1});
    if (name == "bit_xor") return wrap(builder_.CreateXor(vec(0, v8), vec(1, v8)));
    if (name == "bit_and") return wrap(builder_.CreateAnd(vec(0, v8), vec(1, v8)));
    if (name == "bit_or") return wrap(builder_.CreateOr(vec(0, v8), vec(1, v8)));
    if (name == "add32") return wrap(builder_.CreateAdd(vec(0, v32), vec(1, v32)));
    if (name == "sub8") return wrap(builder_.CreateSub(vec(0, v8), vec(1, v8)));
    if (name == "sum8") {
        auto* wide = llvm::FixedVectorType::get(i64_ty_, 16);
        return builder_.CreateAddReduce(builder_.CreateZExt(vec(0, v8), wide));
    }
    if (name == "eq8") return wrap(builder_.CreateSExt(builder_.CreateICmpEQ(vec(0, v8), vec(1, v8)), v8));
    if (name == "less8") return wrap(builder_.CreateSExt(builder_.CreateICmpULT(vec(0, v8), vec(1, v8)), v8));
    if (name == "mask8") {
        llvm::Value* bits = builder_.CreateBitCast(builder_.CreateICmpSLT(vec(0, v8), zero), i16_ty_);
        return builder_.CreateZExt(bits, i32_ty_);
    }
    if (name == "shift_left64") return wrap(builder_.CreateShl(vec(0, v64), constant(1)));
    if (name == "shift_right64") return wrap(builder_.CreateLShr(vec(0, v64), constant(1)));
    if (name == "shift_right_signed32") return wrap(builder_.CreateAShr(vec(0, v32), constant(1)));
    if (name == "bytes_up") return window(zero, vec(0, v8), 16 - constant(1));
    if (name == "bytes_down") return window(vec(0, v8), zero, constant(1));
    if (name == "window8") return window(vec(0, v8), vec(1, v8), constant(2));
    if (name == "shuffle32") {
        const uint64_t order = constant(1);
        const int mask[] = {static_cast<int>(order & 3), static_cast<int>(order >> 2 & 3),
                            static_cast<int>(order >> 4 & 3), static_cast<int>(order >> 6 & 3)};
        return wrap(builder_.CreateShuffleVector(vec(0, v32), mask));
    }
    const auto byte = [&](size_t i) { return builder_.getInt8(static_cast<uint8_t>(constant(i))); };
    if (mod_->getTargetTriple().getArch() == llvm::Triple::aarch64) {
        if (name == "shuffle8") {
            return wrap(builder_.CreateIntrinsic(Intr::aarch64_neon_tbl1, {v8}, {vec(0, v8), vec(1, v8)}));
        }
        if (name == "sha256_h") return call(Intr::aarch64_crypto_sha256h, {vec(0, v32), vec(1, v32), vec(2, v32)});
        if (name == "sha256_h2") return call(Intr::aarch64_crypto_sha256h2, {vec(0, v32), vec(1, v32), vec(2, v32)});
        if (name == "sha256_su0") return call(Intr::aarch64_crypto_sha256su0, {vec(0, v32), vec(1, v32)});
        if (name == "sha256_su1") {
            return call(Intr::aarch64_crypto_sha256su1, {vec(0, v32), vec(1, v32), vec(2, v32)});
        }
    } else {
        if (name == "shuffle8") return call(Intr::x86_ssse3_pshuf_b_128, {vec(0, v8), vec(1, v8)});
        if (name == "aes_enc") return call(Intr::x86_aesni_aesenc, {vec(0, v64), vec(1, v64)});
        if (name == "aes_enc_last") return call(Intr::x86_aesni_aesenclast, {vec(0, v64), vec(1, v64)});
        if (name == "aes_dec") return call(Intr::x86_aesni_aesdec, {vec(0, v64), vec(1, v64)});
        if (name == "aes_dec_last") return call(Intr::x86_aesni_aesdeclast, {vec(0, v64), vec(1, v64)});
        if (name == "aes_inverse_mix") return call(Intr::x86_aesni_aesimc, {vec(0, v64)});
        if (name == "aes_key_assist") return call(Intr::x86_aesni_aeskeygenassist, {vec(0, v64), byte(1)});
        if (name == "clmul") return call(Intr::x86_pclmulqdq, {vec(0, v64), vec(1, v64), byte(2)});
        if (name == "sha256_rounds2") return call(Intr::x86_sha256rnds2, {vec(0, v32), vec(1, v32), vec(2, v32)});
        if (name == "sha256_msg1") return call(Intr::x86_sha256msg1, {vec(0, v32), vec(1, v32)});
        if (name == "sha256_msg2") return call(Intr::x86_sha256msg2, {vec(0, v32), vec(1, v32)});
    }
    diag_.report_error(span, std::format("'simd.{}' is not available on this architecture", name));
    return llvm::Constant::getNullValue(result);
}

// Emits an atomic operation. args holds the call's arguments before the memory orderings.
llvm::Value* CodegenImpl::emit_atomic(FuncCtx& fctx, const ResolvedCall& rc, const CallExpr& call,
                                      llvm::ArrayRef<llvm::Value*> args) {
    using Kind = ResolvedCall::Kind;
    const auto order = [&](size_t index) {
        return to_llvm_ordering(sema_.comptime_expr_values.at(call.args[index].get()));
    };
    if (rc.kind == Kind::IntrinsicAtomicFence) {
        builder_.CreateFence(order(0));
        return llvm::UndefValue::get(void_ty_);
    }
    // LLVM has no atomic i1 operations, so a bool uses its whole byte.
    llvm::Type* type = to_llvm_type(sema_.func_sigs.at(rc.func).type_args[0]);
    llvm::Type* memory_type = type == bool_ty_ ? builder_.getInt8Ty() : type;
    const llvm::Align align = mod_->getDataLayout().getABITypeAlign(memory_type);
    const auto operand = [&](size_t index) { return builder_.CreateZExt(args[index], memory_type); };
    const auto result = [&](llvm::Value* value) { return builder_.CreateTrunc(value, type); };
    llvm::Value* ptr = args[0];
    emit_nil_ptr_check(fctx, ptr);
    switch (rc.kind) {
    case Kind::IntrinsicAtomicLoad: {
        auto* load = builder_.CreateAlignedLoad(memory_type, ptr, align, "atomic.load");
        load->setAtomic(order(1));
        return result(load);
    }
    case Kind::IntrinsicAtomicStore:
        builder_.CreateAlignedStore(operand(1), ptr, align)->setAtomic(order(2));
        return llvm::UndefValue::get(void_ty_);
    case Kind::IntrinsicAtomicSwap:
        return result(builder_.CreateAtomicRMW(llvm::AtomicRMWInst::Xchg, ptr, operand(1), align, order(2)));
    case Kind::IntrinsicAtomicAdd:
        return builder_.CreateAdd(
            builder_.CreateAtomicRMW(llvm::AtomicRMWInst::Add, ptr, args[1], align, order(2)), args[1]);
    default: {
        auto* swap = builder_.CreateAtomicCmpXchg(ptr, operand(1), operand(2), align, order(3), order(4));
        return builder_.CreateExtractValue(swap, 1, "atomic.swapped");
    }
    }
}

llvm::GlobalVariable* CodegenImpl::fmt_any_descs() {
    if (fmt_any_descs_ != nullptr) {
        return fmt_any_descs_;
    }
    const TypeRegistry& types = sema_.types;
    const Type* order[] = {types.bool_t(), types.i8_t(),  types.i16_t(), types.i32_t(),
                           types.i64_t(),  types.u8_t(),  types.u16_t(), types.u32_t(),
                           types.u64_t(),  types.f32_t(), types.f64_t(), types.string_t()};
    std::vector<llvm::Constant*> descs;
    for (const Type* type : order) {
        descs.push_back(get_or_create_type_desc(type));
    }
    auto* array_ty = llvm::ArrayType::get(ptr_ty_, descs.size());
    fmt_any_descs_ = new llvm::GlobalVariable(*mod_, array_ty, true, llvm::GlobalValue::PrivateLinkage,
                                              llvm::ConstantArray::get(array_ty, descs), "__baf_fmt_any_descs");
    return fmt_any_descs_;
}

llvm::Value* CodegenImpl::pack_fmt_arg(const Type* aty, llvm::Value* aval) {
    llvm::Value* entry = llvm::Constant::getNullValue(baf_fmt_arg_ty_);
    if (aty->is_signed()) {
        llvm::Value* v64 = (aty->bit_width() < 64) ? builder_.CreateSExt(aval, i64_ty_) : aval;
        entry = builder_.CreateInsertValue(entry, llvm::ConstantInt::get(i64_ty_, 0), 0);
        entry = builder_.CreateInsertValue(entry, v64, 1);
    } else if (aty->is_unsigned()) {
        llvm::Value* v64 = (aty->bit_width() < 64) ? builder_.CreateZExt(aval, i64_ty_) : aval;
        entry = builder_.CreateInsertValue(entry, llvm::ConstantInt::get(i64_ty_, 1), 0);
        entry = builder_.CreateInsertValue(entry, v64, 1);
    } else if (aty->is_float()) {
        llvm::Value* vf64 = (aty->bit_width() < 64) ? builder_.CreateFPExt(aval, f64_ty_) : aval;
        entry = builder_.CreateInsertValue(entry, llvm::ConstantInt::get(i64_ty_, 2), 0);
        entry = builder_.CreateInsertValue(entry, vf64, 2);
    } else if (aty->is_bool()) {
        llvm::Value* v64 = builder_.CreateZExt(aval, i64_ty_);
        entry = builder_.CreateInsertValue(entry, llvm::ConstantInt::get(i64_ty_, 3), 0);
        entry = builder_.CreateInsertValue(entry, v64, 1);
    } else if (aty->is_string()) {
        llvm::Value* sdata = builder_.CreateExtractValue(aval, 0);
        llvm::Value* slen = builder_.CreateExtractValue(aval, 1);
        entry = builder_.CreateInsertValue(entry, llvm::ConstantInt::get(i64_ty_, 4), 0);
        entry = builder_.CreateInsertValue(entry, slen, 1);
        entry = builder_.CreateInsertValue(entry, sdata, 3);
    }
    return entry;
}

llvm::Value* CodegenImpl::emit_call(const CallExpr& call, const Expr* call_expr, FuncCtx& fctx,
                                   const CallInputs* captured) {
    const ResolvedCall& rc = sema_.calls.at(&call);
    auto argument = [&](size_t index) {
        return captured ? captured->args[index] : emit_expr(call.args[index].get(), fctx);
    };
    // The location this call reports or passes on. A deferred call captured it where it was written.
    auto location = [&]() -> llvm::Value* {
        if (captured != nullptr && captured->location != nullptr) return captured->location;
        return call_location(fctx, call_expr->span);
    };

    if (rc.kind == ResolvedCall::Kind::EnumConstruct) {
        return emit_enum_construct(call, call_expr, fctx);
    }
    if (rc.kind == ResolvedCall::Kind::BuiltinEnumFrom) {
        llvm::Value* src = emit_expr(call.args[0].get(), fctx);
        const Type* src_ty = sema_.expr_types.at(call.args[0].get());
        return emit_enum_from(src, src_ty, rc.conversion_target, fctx.fn);
    }
    if (rc.kind == ResolvedCall::Kind::BuiltinEnumName) {
        const auto& fe = std::get<FieldExpr>(call.callee->node);
        llvm::Value* value = emit_expr(fe.base.get(), fctx);
        if (rc.receiver_auto_deref) {
            emit_nil_ptr_check(fctx, value);
            value = builder_.CreateLoad(to_llvm_type(rc.conversion_target), value, "enum.val");
        }
        return emit_enum_name(value, rc.conversion_target, fctx.fn);
    }

    if (rc.kind == ResolvedCall::Kind::BuiltinLen) {
        const Type* aty = sema_.expr_types.at(call.args[0].get());
        if (aty->is_array()) {
            // Only an operand that calls a function has an effect to keep.
            if (expr_may_have_effects(call.args[0].get())) {
                emit_expr(call.args[0].get(), fctx);
            }
            return llvm::ConstantInt::get(i64_ty_, aty->array_len);
        }
        llvm::Value* v = emit_expr(call.args[0].get(), fctx);
        if (aty->is_map()) {
            return emit_map_call(aty, &MapFuncs::len, {v}, "map.len");
        }
        return builder_.CreateExtractValue(v, 1, "len");
    }

    if (rc.kind == ResolvedCall::Kind::BuiltinCap) {
        llvm::Value* v = emit_expr(call.args[0].get(), fctx);
        return builder_.CreateExtractValue(v, 2, "slice.cap");
    }

    if (rc.kind == ResolvedCall::Kind::BuiltinUnbox) {
        const Type* target = rc.conversion_target;
        const Type* result_type = sema_.expr_types.at(call_expr);
        const Type* source = sema_.expr_types.at(call.args[0].get());
        llvm::Value* boxed = argument(0);
        llvm::Value* data = builder_.CreateExtractValue(boxed, 1, "any.data");
        llvm::Type* value_type = to_llvm_type(target);
        llvm::Value* zero = llvm::Constant::getNullValue(value_type);
        llvm::Value* matches;
        llvm::Value* value;
        if (target->is_interface()) {
            llvm::Value* itab;
            if (!source->is_any() && type_satisfies_interface(source, target, sema_, any_package_id)) {
                // Every value of the source type implements target, so only nil fails.
                value = emit_convert_interface(boxed, source, target);
                itab = builder_.CreateExtractValue(value, 0, "unbox.itab");
            } else {
                itab = emit_find_itab(emit_dynamic_type_desc(boxed, source), target, fctx.pkg_id);
                value = llvm::UndefValue::get(baf_iface_ty_);
                value = builder_.CreateInsertValue(value, itab, 0);
                value = builder_.CreateInsertValue(value, data, 1);
            }
            matches = builder_.CreateICmpNE(itab, llvm::ConstantPointerNull::get(ptr_ty_), "unbox.matches");
            value = builder_.CreateSelect(matches, value, zero, "unbox.value");
        } else if (target->is_pointer()) {
            matches = builder_.CreateICmpEQ(emit_dynamic_type_desc(boxed, source), get_or_create_type_desc(target),
                                            "any.matches");
            value = builder_.CreateSelect(matches, data, zero);
        } else {
            matches = builder_.CreateICmpEQ(emit_dynamic_type_desc(boxed, source), get_or_create_type_desc(target),
                                            "any.matches");
            auto* from = builder_.GetInsertBlock();
            auto* load = llvm::BasicBlock::Create(*ctx_, "unbox.load", fctx.fn);
            auto* done = llvm::BasicBlock::Create(*ctx_, "unbox.done", fctx.fn);
            builder_.CreateCondBr(matches, load, done);
            builder_.SetInsertPoint(load);
            llvm::Value* payload = builder_.CreateLoad(value_type, data);
            builder_.CreateBr(done);
            builder_.SetInsertPoint(done);
            auto* phi = builder_.CreatePHI(value_type, 2);
            phi->addIncoming(zero, from);
            phi->addIncoming(payload, load);
            value = phi;
        }
        llvm::Value* result = llvm::UndefValue::get(to_llvm_type(result_type));
        result = builder_.CreateInsertValue(result, value, 0);
        result = builder_.CreateInsertValue(result, matches, 1);
        record_temp_root(fctx, call_expr, result_type, result);
        return result;
    }

    if (rc.kind == ResolvedCall::Kind::BuiltinAppend && call.spread) {
        const Type* slice_ty = sema_.expr_types.at(call.args[0].get());
        llvm::AllocaInst* s_tmp = create_entry_alloca(fctx, baf_slice_ty_, "app.s");
        llvm::Value* s_val = emit_expr(call.args[0].get(), fctx);
        record_temp_root(fctx, call_expr, slice_ty, s_val);
        // A str source has the same data and length fields as a slice.
        llvm::Value* src = emit_expr(call.args[1].get(), fctx);
        llvm::Value* src_data = builder_.CreateExtractValue(src, 0, "app.src_data");
        llvm::Value* src_len = builder_.CreateExtractValue(src, 1, "app.src_len");
        builder_.CreateStore(s_val, s_tmp);
        builder_.CreateCall(slice_append_slice_into_,
                            {s_tmp, get_or_create_type_desc(slice_ty->elem), src_data, src_len, s_tmp});
        llvm::Value* result = builder_.CreateLoad(baf_slice_ty_, s_tmp, "app.res");
        record_temp_root(fctx, call_expr, slice_ty, result);
        return result;
    }

    if (rc.kind == ResolvedCall::Kind::BuiltinAppend) {
        const Type* slice_ty = sema_.expr_types.at(call.args[0].get());
        const Type* elem_ty = slice_ty->elem;
        llvm::Type* elem_llvm = to_llvm_type(elem_ty);
        llvm::Constant* elem_desc = get_or_create_type_desc(elem_ty);
        llvm::AllocaInst* s_tmp = create_entry_alloca(fctx, baf_slice_ty_, "app.s");
        llvm::AllocaInst* elem_tmp = create_entry_alloca(fctx, elem_llvm, "app.e");

        llvm::Value* s_val = emit_expr(call.args[0].get(), fctx);
        record_temp_root(fctx, call_expr, slice_ty, s_val);

        for (size_t i = 1; i < call.args.size(); ++i) {
            llvm::Value* ev = emit_expr(call.args[i].get(), fctx);
            llvm::Value* data = builder_.CreateExtractValue(s_val, 0, "app.data");
            llvm::Value* len = builder_.CreateExtractValue(s_val, 1, "app.len");
            llvm::Value* cap = builder_.CreateExtractValue(s_val, 2, "app.cap");
            llvm::Value* has_cap = builder_.CreateICmpSLT(len, cap, "app.has_cap");

            auto* fast_bb = llvm::BasicBlock::Create(*ctx_, "app.fast", fctx.fn);
            auto* grow_bb = llvm::BasicBlock::Create(*ctx_, "app.grow", fctx.fn);
            auto* merge_bb = llvm::BasicBlock::Create(*ctx_, "app.merge", fctx.fn);
            builder_.CreateCondBr(has_cap, fast_bb, grow_bb);

            builder_.SetInsertPoint(fast_bb);
            llvm::Value* dst = builder_.CreateInBoundsGEP(elem_llvm, data, len, "app.dst");
            builder_.CreateStore(ev, dst);
            llvm::Value* new_len = builder_.CreateAdd(len, llvm::ConstantInt::get(i64_ty_, 1), "app.new_len", false, true);
            llvm::Value* fast_slice = builder_.CreateInsertValue(s_val, new_len, 1, "app.fast_slice");
            llvm::BasicBlock* fast_end = builder_.GetInsertBlock();
            builder_.CreateBr(merge_bb);

            builder_.SetInsertPoint(grow_bb);
            builder_.CreateStore(s_val, s_tmp);
            builder_.CreateStore(ev, elem_tmp);
            builder_.CreateCall(slice_append_into_, {s_tmp, elem_desc, elem_tmp, s_tmp});
            llvm::Value* grow_slice = builder_.CreateLoad(baf_slice_ty_, s_tmp, "app.grow_slice");
            llvm::BasicBlock* grow_end = builder_.GetInsertBlock();
            builder_.CreateBr(merge_bb);

            builder_.SetInsertPoint(merge_bb);
            llvm::PHINode* phi = builder_.CreatePHI(baf_slice_ty_, 2, "app.res");
            phi->addIncoming(fast_slice, fast_end);
            phi->addIncoming(grow_slice, grow_end);
            s_val = phi;
            record_temp_root(fctx, call_expr, slice_ty, s_val);
        }
        return s_val;
    }

    if (rc.kind == ResolvedCall::Kind::BuiltinGrow) {
        const Type* target_ty = sema_.expr_types.at(call.args[0].get());
        llvm::Value* target = emit_expr(call.args[0].get(), fctx);
        if (target_ty->is_map()) {
            llvm::Value* n = to_i64(emit_expr(call.args[1].get(), fctx), sema_.expr_types.at(call.args[1].get()));
            emit_map_call(target_ty, &MapFuncs::grow, {target, n});
            return llvm::UndefValue::get(void_ty_);
        }
        record_temp_root(fctx, call_expr, target_ty, target);
        llvm::Value* n = to_i64(emit_expr(call.args[1].get(), fctx), sema_.expr_types.at(call.args[1].get()));
        llvm::AllocaInst* s_tmp = create_entry_alloca(fctx, baf_slice_ty_, "grow.s");
        builder_.CreateStore(target, s_tmp);
        builder_.CreateCall(slice_grow_into_, {s_tmp, get_or_create_type_desc(target_ty->elem), n, s_tmp});
        llvm::Value* result = builder_.CreateLoad(baf_slice_ty_, s_tmp, "grow.res");
        record_temp_root(fctx, call_expr, target_ty, result);
        return result;
    }

    if (rc.kind == ResolvedCall::Kind::BuiltinShrink) {
        const Type* map_ty = sema_.expr_types.at(call.args[0].get());
        return emit_map_call(map_ty, &MapFuncs::shrink, {argument(0)}, "map.shrunk");
    }

    if (rc.kind == ResolvedCall::Kind::BuiltinDelete) {
        const Type* map_ty = sema_.expr_types.at(call.args[0].get());
        llvm::Value* m = argument(0);
        // A deferred delete captured its key when the defer ran, so it was copied then.
        llvm::Value* kv = captured ? captured->args[1] : emit_map_probe_key(map_ty, call.args[1].get(), fctx);
        emit_map_call(map_ty, &MapFuncs::remove, {m, kv});
        return llvm::UndefValue::get(void_ty_);
    }

    if (rc.kind == ResolvedCall::Kind::BuiltinCopy) {
        const Type* dst_ty = sema_.expr_types.at(call.args[0].get());
        llvm::Value* dst_val = emit_expr(call.args[0].get(), fctx);
        llvm::Value* src_val = emit_expr(call.args[1].get(), fctx);
        llvm::Value* dst_data = builder_.CreateExtractValue(dst_val, 0, "copy.dst_data");
        llvm::Value* dst_len = builder_.CreateExtractValue(dst_val, 1, "copy.dst_len");
        llvm::Value* src_data = builder_.CreateExtractValue(src_val, 0, "copy.src_data");
        llvm::Value* src_len = builder_.CreateExtractValue(src_val, 1, "copy.src_len");
        uint64_t elem_sz = mod_->getDataLayout().getTypeAllocSize(to_llvm_type(dst_ty->elem));

        llvm::Value* null_ptr = llvm::ConstantPointerNull::get(ptr_ty_);
        llvm::Value* zero_i64 = llvm::ConstantInt::get(i64_ty_, 0);
        llvm::Value* dst_ok = builder_.CreateAnd(
            builder_.CreateICmpNE(dst_data, null_ptr, "copy.dst_nn"),
            builder_.CreateICmpSGT(dst_len, zero_i64, "copy.dst_pos"));
        llvm::Value* src_ok = builder_.CreateAnd(
            builder_.CreateICmpNE(src_data, null_ptr, "copy.src_nn"),
            builder_.CreateICmpSGT(src_len, zero_i64, "copy.src_pos"));
        llvm::Value* can_copy = builder_.CreateAnd(dst_ok, src_ok, "copy.can");

        llvm::BasicBlock* entry_bb = builder_.GetInsertBlock();
        auto* do_bb = llvm::BasicBlock::Create(*ctx_, "copy.do", fctx.fn);
        auto* done_bb = llvm::BasicBlock::Create(*ctx_, "copy.done", fctx.fn);
        builder_.CreateCondBr(can_copy, do_bb, done_bb);

        builder_.SetInsertPoint(do_bb);
        llvm::Value* use_dst = builder_.CreateICmpSLT(dst_len, src_len, "copy.cmp");
        llvm::Value* n = builder_.CreateSelect(use_dst, dst_len, src_len, "copy.n");
        if (elem_sz > 0) {
            llvm::Value* bytes = (elem_sz == 1)
                                     ? n
                                     : builder_.CreateMul(n, llvm::ConstantInt::get(i64_ty_, elem_sz), "copy.bytes");
            auto* move = builder_.CreateMemMove(dst_data, llvm::MaybeAlign(1), src_data, llvm::MaybeAlign(1), bytes);
            if (count_gc_ptrs_in_type(dst_ty->elem) > 0) {
                move->setMetadata(kMovesReferences, llvm::MDNode::get(*ctx_, {}));
            }
        }
        builder_.CreateBr(done_bb);

        builder_.SetInsertPoint(done_bb);
        llvm::PHINode* phi = builder_.CreatePHI(i64_ty_, 2, "copy.res");
        phi->addIncoming(zero_i64, entry_bb);
        phi->addIncoming(n, do_bb);
        return phi;
    }

    if (rc.kind == ResolvedCall::Kind::BuiltinFmtPrintf || rc.kind == ResolvedCall::Kind::BuiltinFmtSprintf) {
        const bool returns_string = rc.kind == ResolvedCall::Kind::BuiltinFmtSprintf;
        auto format_argument = [&](size_t index) {
            const Expr* expr = call.args[index].get();
            llvm::Value* value = argument(index);
            if (returns_string && !captured) {
                record_temp_root(fctx, expr, sema_.expr_types.at(expr), value);
            }
            return value;
        };
        llvm::Value* fmt_val = format_argument(0);
        llvm::Value* fmt_data = builder_.CreateExtractValue(fmt_val, 0, "fmt.data");
        llvm::Value* fmt_len = builder_.CreateExtractValue(fmt_val, 1, "fmt.len");

        if (call.spread) {
            // The arguments are a []any, which the runtime converts to format arguments.
            llvm::Value* values = format_argument(1);
            llvm::AllocaInst* values_tmp = create_entry_alloca(fctx, baf_slice_ty_, "fmt.values");
            builder_.CreateStore(values, values_tmp);
            llvm::Value* result = nullptr;
            if (returns_string) {
                result = builder_.CreateCall(rt_sprintf_any_, {fmt_data, fmt_len, values_tmp, fmt_any_descs()},
                                             "sprintf.res");
            } else {
                builder_.CreateCall(rt_printf_any_, {fmt_data, fmt_len, values_tmp, fmt_any_descs()});
            }
            if (!returns_string) {
                return llvm::UndefValue::get(void_ty_);
            }
            record_temp_root(fctx, call_expr, sema_.types.string_t(), result);
            return result;
        }

        const size_t n_args = call.args.size() - 1;
        llvm::Value* args = llvm::ConstantPointerNull::get(ptr_ty_);
        if (n_args != 0) {
            llvm::ArrayType* arr_ty = llvm::ArrayType::get(baf_fmt_arg_ty_, n_args);
            args = create_entry_alloca(fctx, arr_ty, "fmt.args");
            for (size_t i = 0; i < n_args; ++i) {
                const Type* ty = sema_.expr_types.at(call.args[i + 1].get());
                llvm::Value* entry = pack_fmt_arg(ty, format_argument(i + 1));
                llvm::Value* slot = builder_.CreateConstInBoundsGEP2_64(arr_ty, args, 0, i);
                builder_.CreateStore(entry, slot);
            }
        }

        llvm::Value* count = llvm::ConstantInt::get(i64_ty_, n_args);
        if (returns_string) {
            llvm::Value* result = builder_.CreateCall(rt_sprintf_, {fmt_data, fmt_len, args, count}, "sprintf.res");
            record_temp_root(fctx, call_expr, sema_.types.string_t(), result);
            return result;
        }
        builder_.CreateCall(rt_printf_, {fmt_data, fmt_len, args, count});
        return llvm::UndefValue::get(void_ty_);
    }

    if (rc.kind == ResolvedCall::Kind::BuiltinPanic) {
        const Expr* arg_e = call.args[0].get();
        const Type* orig_ty = sema_.expr_types.at(arg_e);
        const bool is_err_iface = sema_.iface_coercions.contains(arg_e) || orig_ty->is_interface();
        llvm::Value* v = argument(0);
        llvm::Value* loc = location();

        if (orig_ty->is_string() && !is_err_iface) {
            llvm::Value* data = builder_.CreateExtractValue(v, 0, "panic.sdata");
            llvm::Value* slen = builder_.CreateExtractValue(v, 1, "panic.slen");
            builder_.CreateCall(rt_panic_str_, {data, slen, loc});
            builder_.CreateUnreachable();
        } else if (orig_ty->is_nil() && !is_err_iface) {
            llvm::Constant* nil_s = create_global_string("nil", "__baf_panic_nil");
            builder_.CreateCall(rt_panic_str_, {nil_s, llvm::ConstantInt::get(i64_ty_, 3), loc});
            builder_.CreateUnreachable();
        } else if (is_err_iface) {
            llvm::Value* itab = builder_.CreateExtractValue(v, 0, "panic.itab");
            llvm::Value* data = builder_.CreateExtractValue(v, 1, "panic.data");
            llvm::Value* is_nil = builder_.CreateICmpEQ(
                itab, llvm::ConstantPointerNull::get(ptr_ty_), "panic.is_nil");
            auto* nil_bb = llvm::BasicBlock::Create(*ctx_, "panic.nil", fctx.fn);
            auto* err_bb = llvm::BasicBlock::Create(*ctx_, "panic.err", fctx.fn);
            builder_.CreateCondBr(is_nil, nil_bb, err_bb);

            builder_.SetInsertPoint(nil_bb);
            llvm::Constant* nil_s = create_global_string("nil", "__baf_panic_nil");
            builder_.CreateCall(rt_panic_str_, {nil_s, llvm::ConstantInt::get(i64_ty_, 3), loc});
            builder_.CreateUnreachable();

            builder_.SetInsertPoint(err_bb);
            llvm::Value* msg = emit_error_message(itab, data);
            llvm::Value* mdata = builder_.CreateExtractValue(msg, 0, "panic.mdata");
            llvm::Value* mlen = builder_.CreateExtractValue(msg, 1, "panic.mlen");
            builder_.CreateCall(rt_panic_str_, {mdata, mlen, loc});
            builder_.CreateUnreachable();
        } else {
            llvm::AllocaInst* arg_alloca = create_entry_alloca(fctx, baf_fmt_arg_ty_, "panic.arg");
            builder_.CreateStore(pack_fmt_arg(orig_ty, v), arg_alloca);
            builder_.CreateCall(rt_panic_arg_, {arg_alloca, loc});
            builder_.CreateUnreachable();
        }
        return llvm::UndefValue::get(void_ty_);
    }

    if (rc.kind == ResolvedCall::Kind::IntrinsicSqrtF64) {
        return builder_.CreateUnaryIntrinsic(llvm::Intrinsic::sqrt, argument(0));
    }

    if (rc.kind == ResolvedCall::Kind::IntrinsicSyscall1 ||
        rc.kind == ResolvedCall::Kind::IntrinsicSyscall3 ||
        rc.kind == ResolvedCall::Kind::IntrinsicSyscall6) {
        std::vector<llvm::Type*> ptys(call.args.size(), i64_ty_);
        std::vector<llvm::Value*> pvals;
        pvals.reserve(call.args.size());
        for (size_t i = 0; i < call.args.size(); ++i) {
            pvals.push_back(argument(i));
        }
        const bool arm64 = mod_->getTargetTriple().getArch() == llvm::Triple::aarch64;
        const char* constraints;
        if (rc.kind == ResolvedCall::Kind::IntrinsicSyscall1) {
            constraints = arm64 ? "={x0},{x8},0,~{memory}"
                                : "={rax},{rax},{rdi},~{rcx},~{r11},~{memory}";
        } else if (rc.kind == ResolvedCall::Kind::IntrinsicSyscall3) {
            constraints = arm64 ? "={x0},{x8},0,{x1},{x2},~{memory}"
                                : "={rax},{rax},{rdi},{rsi},{rdx},~{rcx},~{r11},~{memory}";
        } else {
            constraints = arm64 ? "={x0},{x8},0,{x1},{x2},{x3},{x4},{x5},~{memory}"
                                : "={rax},{rax},{rdi},{rsi},{rdx},{r10},{r8},{r9},~{rcx},~{r11},~{memory}";
        }
        auto* fty = llvm::FunctionType::get(i64_ty_, ptys, false);
        llvm::InlineAsm* ia = llvm::InlineAsm::get(fty, arm64 ? "svc #0" : "syscall", constraints, true);
        // Entering a blocking call lets the collector run, which runtime-mode code must not allow.
        const bool may_block = sema_.uses_spawn && !fctx.is_runtime();
        if (may_block) {
            builder_.CreateCall(task_block_begin_);
        }
        llvm::Value* result = builder_.CreateCall(ia, pvals, "syscall.ret");
        if (may_block) {
            builder_.CreateCall(task_block_end_);
        }
        return result;
    }

    if (rc.kind == ResolvedCall::Kind::IntrinsicStrDataAddr ||
        rc.kind == ResolvedCall::Kind::IntrinsicSliceDataAddr) {
        llvm::Value* agg = argument(0);
        llvm::Value* data_ptr = builder_.CreateExtractValue(agg, 0, "data.ptr");
        return builder_.CreatePtrToInt(data_ptr, i64_ty_, "data.addr");
    }

    if (rc.kind == ResolvedCall::Kind::IntrinsicStrFromBytes) {
        // The string shares the slice's bytes. Escape analysis follows the data
        // pointer through these instructions, as it does for a slice expression.
        llvm::Value* bytes = argument(0);
        llvm::Value* s = llvm::UndefValue::get(baf_string_ty_);
        s = builder_.CreateInsertValue(s, builder_.CreateExtractValue(bytes, 0, "bytes.ptr"), 0);
        return builder_.CreateInsertValue(s, builder_.CreateExtractValue(bytes, 1, "bytes.len"), 1, "str");
    }

    if (llvm::Constant* value = emit_layout_query(rc)) {
        return value;
    }

    if (rc.kind >= ResolvedCall::Kind::IntrinsicAtomicLoad && rc.kind <= ResolvedCall::Kind::IntrinsicAtomicFence) {
        const size_t orders = rc.kind == ResolvedCall::Kind::IntrinsicAtomicCompareAndSwap ? 2 : 1;
        llvm::SmallVector<llvm::Value*, 3> args;
        for (size_t i = 0; i + orders < call.args.size(); ++i) {
            args.push_back(argument(i));
        }
        return emit_atomic(fctx, rc, call, args);
    }

    if (rc.kind == ResolvedCall::Kind::IntrinsicSimd) {
        llvm::SmallVector<llvm::Value*, 3> args;
        for (size_t i = 0; i < call.args.size(); ++i) {
            args.push_back(argument(i));
        }
        return emit_simd(*rc.func, args, call_expr->span);
    }

    switch (rc.kind) {
    case ResolvedCall::Kind::IntrinsicRefFrom: {
        llvm::Value* ref = builder_.CreateIntToPtr(argument(0), ptr_ty_, "ref.from");
        record_temp_root(fctx, call_expr, sema_.expr_types.at(call_expr), ref);
        return ref;
    }
    case ResolvedCall::Kind::IntrinsicStrFrom:
    case ResolvedCall::Kind::IntrinsicSliceFrom: {
        const bool is_str = rc.kind == ResolvedCall::Kind::IntrinsicStrFrom;
        llvm::Value* length = argument(1);
        llvm::Value* value = llvm::UndefValue::get(is_str ? baf_string_ty_ : baf_slice_ty_);
        value = builder_.CreateInsertValue(value, builder_.CreateIntToPtr(argument(0), ptr_ty_), 0);
        value = builder_.CreateInsertValue(value, length, 1);
        if (!is_str) value = builder_.CreateInsertValue(value, length, 2);
        record_temp_root(fctx, call_expr, sema_.expr_types.at(call_expr), value);
        return value;
    }
    case ResolvedCall::Kind::IntrinsicFuncAddr: {
        const auto fn = sema_.func_values.find(call.args[0].get());
        if (fn == sema_.func_values.end()) {
            diag_.report_error(call_expr->span, "'unsafe.func_addr' requires the name of a function");
            return llvm::Constant::getNullValue(i64_ty_);
        }
        return builder_.CreatePtrToInt(get_llvm_func(fn->second), i64_ty_, "func.addr");
    }
    case ResolvedCall::Kind::IntrinsicFuncFrom: {
        llvm::Value* fn = llvm::UndefValue::get(baf_closure_ty_);
        fn = builder_.CreateInsertValue(fn, builder_.CreateIntToPtr(argument(0), ptr_ty_), 0);
        fn = builder_.CreateInsertValue(fn, builder_.CreateIntToPtr(argument(1), ptr_ty_), 1, "func.from");
        record_temp_root(fctx, call_expr, sema_.expr_types.at(call_expr), fn);
        return fn;
    }
    case ResolvedCall::Kind::IntrinsicThreadWord:
        return builder_.CreateAlignedLoad(i64_ty_, thread_word_ptr(argument(0)), llvm::Align(8), true, "thread.word");
    case ResolvedCall::Kind::IntrinsicSetThreadWord:
        builder_.CreateAlignedStore(argument(1), thread_word_ptr(argument(0)), llvm::Align(8), true);
        return llvm::UndefValue::get(void_ty_);
    case ResolvedCall::Kind::IntrinsicFrameAddress:
        return builder_.CreatePtrToInt(
            builder_.CreateIntrinsic(llvm::Intrinsic::frameaddress, {ptr_ty_}, {builder_.getInt32(0)}), i64_ty_,
            "frame.address");
    case ResolvedCall::Kind::IntrinsicTrap:
        builder_.CreateIntrinsic(void_ty_, llvm::Intrinsic::trap, {});
        builder_.CreateUnreachable();
        builder_.SetInsertPoint(llvm::BasicBlock::Create(*ctx_, "trap.dead", fctx.fn));
        return llvm::UndefValue::get(void_ty_);
    case ResolvedCall::Kind::IntrinsicLeadingZeros:
        return builder_.CreateBinaryIntrinsic(llvm::Intrinsic::ctlz, argument(0), builder_.getFalse());
    case ResolvedCall::Kind::IntrinsicTrailingZeros:
        return builder_.CreateBinaryIntrinsic(llvm::Intrinsic::cttz, argument(0), builder_.getFalse());
    case ResolvedCall::Kind::IntrinsicCountOnes:
        return builder_.CreateUnaryIntrinsic(llvm::Intrinsic::ctpop, argument(0));
    case ResolvedCall::Kind::IntrinsicAtomicSpinHint:
        if (mod_->getTargetTriple().getArch() == llvm::Triple::aarch64) {
            constexpr uint32_t yield_hint = 1;
            builder_.CreateIntrinsic(void_ty_, llvm::Intrinsic::aarch64_hint, {builder_.getInt32(yield_hint)});
        } else {
            builder_.CreateIntrinsic(void_ty_, llvm::Intrinsic::x86_sse2_pause, {});
        }
        return llvm::UndefValue::get(void_ty_);
    case ResolvedCall::Kind::IntrinsicKeyBits: {
        llvm::Value* key = argument(0);
        if (key->getType()->isPointerTy()) return builder_.CreatePtrToInt(key, i64_ty_, "key.bits");
        if (key->getType()->isFloatingPointTy()) {
            key = builder_.CreateBitCast(key, builder_.getIntNTy(key->getType()->getScalarSizeInBits()));
        }
        return builder_.CreateZExt(key, i64_ty_, "key.bits");
    }
    case ResolvedCall::Kind::IntrinsicKeyHash: {
        const Type* key_ty = sema_.func_sigs.at(rc.func).type_args[0];
        return emit_map_key_hash(argument(0), argument(1), key_ty, fctx.fn);
    }
    case ResolvedCall::Kind::IntrinsicKeyEq: {
        const Type* key_ty = sema_.func_sigs.at(rc.func).type_args[0];
        return emit_map_key_eq(argument(0), argument(1), key_ty, fctx.fn);
    }
    case ResolvedCall::Kind::IntrinsicSourceHere:
    case ResolvedCall::Kind::IntrinsicSourceCaller: {
        // Sema allows caller() only where the function has its caller's location.
        llvm::Value* loc = rc.kind == ResolvedCall::Kind::IntrinsicSourceCaller ? location()
                                                                               : site_location(fctx, call_expr->span);
        return builder_.CreateLoad(to_llvm_type(sema_.expr_types.at(call_expr)), loc, "source.loc");
    }
    case ResolvedCall::Kind::IntrinsicLikely:
    case ResolvedCall::Kind::IntrinsicUnlikely: {
        const bool expected = rc.kind == ResolvedCall::Kind::IntrinsicLikely;
        return builder_.CreateIntrinsic(bool_ty_, llvm::Intrinsic::expect,
                                        {argument(0), builder_.getInt1(expected)}, nullptr,
                                        expected ? "likely" : "unlikely");
    }
    case ResolvedCall::Kind::IntrinsicMulHigh: {
        llvm::Type* wide = builder_.getInt128Ty();
        llvm::Value* product = builder_.CreateMul(builder_.CreateZExt(argument(0), wide),
                                                  builder_.CreateZExt(argument(1), wide), "", true, false);
        return builder_.CreateTrunc(builder_.CreateLShr(product, 64), i64_ty_, "mul.high");
    }
    case ResolvedCall::Kind::IntrinsicAddHigh: {
        // The carry out of a + b, computed in 128 bits so that it lowers to
        // add-with-carry rather than a comparison and branch.
        llvm::Type* wide = builder_.getInt128Ty();
        llvm::Value* sum = builder_.CreateAdd(builder_.CreateZExt(argument(0), wide),
                                              builder_.CreateZExt(argument(1), wide), "", true, false);
        return builder_.CreateTrunc(builder_.CreateLShr(sum, 64), i64_ty_, "add.high");
    }
    case ResolvedCall::Kind::IntrinsicSecretMask: {
        // Hide the mask's range from LLVM. Given knowledge that it is all
        // zeros or all ones, LLVM can turn bitwise selection into a branch
        // or a select between two source addresses. A tied register operand
        // leaves the bits unchanged without exposing their value to LLVM.
        auto* type = llvm::FunctionType::get(i64_ty_, {i64_ty_}, false);
        auto* opaque = llvm::InlineAsm::get(type, "", "=r,0", false);
        return builder_.CreateCall(opaque, {builder_.CreateNeg(argument(0))}, "secret.mask");
    }
    case ResolvedCall::Kind::IntrinsicClearSecret:
    case ResolvedCall::Kind::IntrinsicClearSecretValue: {
        // A volatile memset cannot be removed as a dead store. Only types
        // without traced references reach this intrinsic, so no GC write
        // barrier is needed.
        const Type* element = sema_.func_sigs.at(rc.func).type_args[0];
        const uint64_t bytes = mod_->getDataLayout().getTypeAllocSize(to_llvm_type(element));
        llvm::Value* data = argument(0);
        llvm::Value* size = builder_.getInt64(bytes);
        if (rc.kind == ResolvedCall::Kind::IntrinsicClearSecret) {
            llvm::Value* length = builder_.CreateExtractValue(data, 1, "secret.len");
            data = builder_.CreateExtractValue(data, 0, "secret.ptr");
            size = builder_.CreateMul(length, size);
        } else {
            emit_nil_ptr_check(fctx, data);
        }
        builder_.CreateMemSet(data, builder_.getInt8(0), size, llvm::MaybeAlign(1), true);
        return llvm::UndefValue::get(void_ty_);
    }
    case ResolvedCall::Kind::IntrinsicRefAddr:
        return builder_.CreatePtrToInt(argument(0), i64_ty_, "ref.addr");
    case ResolvedCall::Kind::IntrinsicBitCast: {
        // Sema checked that both types have the same size and hold no
        // references. A round trip through memory works for every such pair,
        // and LLVM folds it into a bitcast or register move.
        const auto& type_args = sema_.func_sigs.at(rc.func).type_args;
        llvm::Type* to = to_llvm_type(type_args[0]);
        llvm::Type* from = to_llvm_type(type_args[1]);
        const llvm::DataLayout& layout = mod_->getDataLayout();
        llvm::AllocaInst* slot = create_entry_alloca(fctx, from, "bitcast.slot");
        slot->setAlignment(std::max(layout.getABITypeAlign(from), layout.getABITypeAlign(to)));
        builder_.CreateStore(argument(0), slot);
        return builder_.CreateLoad(to, slot, "bitcast");
    }
    case ResolvedCall::Kind::IntrinsicRawLoad:
    case ResolvedCall::Kind::IntrinsicRawLoadUnaligned:
    case ResolvedCall::Kind::IntrinsicRawStore:
    case ResolvedCall::Kind::IntrinsicRawStoreUnaligned: {
        // Pointees hold no collected references, so neither roots nor write barriers apply.
        const bool unaligned = rc.kind == ResolvedCall::Kind::IntrinsicRawLoadUnaligned ||
                               rc.kind == ResolvedCall::Kind::IntrinsicRawStoreUnaligned;
        llvm::Type* type = to_llvm_type(sema_.func_sigs.at(rc.func).type_args[0]);
        const llvm::Align align = unaligned ? llvm::Align(1) : mod_->getDataLayout().getABITypeAlign(type);
        llvm::Value* ptr = builder_.CreateIntToPtr(argument(0), ptr_ty_, "raw.ptr");
        if (rc.kind == ResolvedCall::Kind::IntrinsicRawLoad ||
            rc.kind == ResolvedCall::Kind::IntrinsicRawLoadUnaligned) {
            return builder_.CreateAlignedLoad(type, ptr, align, "raw.load");
        }
        builder_.CreateAlignedStore(argument(1), ptr, align);
        return llvm::UndefValue::get(void_ty_);
    }
    default:
        break;
    }

    if (rc.kind == ResolvedCall::Kind::IntrinsicTaskStart && !sema_.uses_spawn) {
        // Sema found no spawn that the program can reach, so it does not start
        // the task runtime. Reaching one anyway is a compiler bug.
        static constexpr std::string_view msg =
            "internal error: a task was spawned in a program built without the task runtime";
        llvm::Constant* text = create_global_string(msg, "__baf_spawn_unreachable");
        builder_.CreateCall(rt_panic_str_, {text, llvm::ConstantInt::get(i64_ty_, msg.size()), location()});
        builder_.CreateUnreachable();
        builder_.SetInsertPoint(llvm::BasicBlock::Create(*ctx_, "spawn.dead", fctx.fn));
        return llvm::UndefValue::get(void_ty_);
    }

    if (rc.kind == ResolvedCall::Kind::IntrinsicTaskStart) {
        llvm::Value* cancel_val = argument(0);
        llvm::Value* state_ptr = argument(1);
        llvm::Value* clos = argument(2);
        llvm::Value* fn_ptr = builder_.CreateExtractValue(clos, 0, "task.fn");
        llvm::Value* env_ptr = builder_.CreateExtractValue(clos, 1, "task.env");

        const FuncDecl* runner_decl = sema_.func_values.at(call.args[3].get());
        llvm::Function* bridge_fn = nullptr;
        if (auto it = task_runner_bridges_.find(runner_decl); it != task_runner_bridges_.end()) {
            bridge_fn = it->second;
        } else {
            llvm::Function* runner_fn = get_llvm_func(runner_decl);
            auto* bridge_fty = llvm::FunctionType::get(void_ty_, {ptr_ty_, ptr_ty_, ptr_ty_}, false);
            bridge_fn = llvm::Function::Create(
                bridge_fty, llvm::Function::InternalLinkage,
                std::format("__baf_task_runner_bridge_{}", task_runner_bridges_.size()), *mod_);
            llvm::IRBuilderBase::InsertPointGuard guard(builder_);
            builder_.SetInsertPoint(llvm::BasicBlock::Create(*ctx_, "entry", bridge_fn));
            auto ait = bridge_fn->arg_begin();
            llvm::Value* b_state = &*ait++;
            llvm::Value* b_fn = &*ait++;
            llvm::Value* b_env = &*ait++;
            llvm::Value* b_clos = llvm::UndefValue::get(baf_closure_ty_);
            b_clos = builder_.CreateInsertValue(b_clos, b_fn, 0);
            b_clos = builder_.CreateInsertValue(b_clos, b_env, 1);
            auto* tc = builder_.CreateCall(runner_fn, {b_state, b_clos});
            tc->setTailCall(true);
            builder_.CreateRetVoid();
            task_runner_bridges_.emplace(runner_decl, bridge_fn);
        }

        builder_.CreateCall(task_spawn_child_, {bridge_fn, state_ptr, fn_ptr, env_ptr, cancel_val});
        return llvm::UndefValue::get(void_ty_);
    }

    if (rc.kind == ResolvedCall::Kind::Conversion) {
        const Type* src_ty = sema_.expr_types.at(call.args[0].get());
        const Type* dst_ty = rc.conversion_target;
        llvm::Value* val = emit_expr(call.args[0].get(), fctx);
        if (dst_ty->is_any()) {
            record_temp_root(fctx, call_expr, dst_ty, val);
            return val;
        }
        llvm::Type* dst_llvm = to_llvm_type(dst_ty);
        if (src_ty == dst_ty) {
            return val;
        }
        if (dst_ty->is_string() && src_ty->is_slice()) {
            llvm::AllocaInst* b_tmp = create_entry_alloca(fctx, baf_slice_ty_, "sconv.b");
            llvm::AllocaInst* out_tmp = create_entry_alloca(fctx, baf_string_ty_, "sconv.out");
            builder_.CreateStore(val, b_tmp);
            llvm::Constant* u8_desc = get_or_create_type_desc(sema_.types.u8_t());
            builder_.CreateCall(str_from_bytes_into_, {b_tmp, u8_desc, out_tmp});
            llvm::Value* res = builder_.CreateLoad(baf_string_ty_, out_tmp, "sconv.res");
            record_temp_root(fctx, call_expr, dst_ty, res);
            return res;
        }
        if (src_ty->is_float() && dst_ty->is_float()) {
            return (src_ty->bit_width() < dst_ty->bit_width())
                       ? builder_.CreateFPExt(val, dst_llvm)
                       : builder_.CreateFPTrunc(val, dst_llvm);
        }
        if (src_ty->is_integer() && dst_ty->is_float()) {
            return src_ty->is_signed()
                       ? builder_.CreateSIToFP(val, dst_llvm)
                       : builder_.CreateUIToFP(val, dst_llvm);
        }
        if (src_ty->is_float() && dst_ty->is_integer()) {
            return dst_ty->is_signed()
                       ? builder_.CreateFPToSI(val, dst_llvm)
                       : builder_.CreateFPToUI(val, dst_llvm);
        }
        if (src_ty->is_integer() && dst_ty->is_integer()) {
            if (src_ty->bit_width() < dst_ty->bit_width()) {
                return src_ty->is_signed()
                           ? builder_.CreateSExt(val, dst_llvm)
                           : builder_.CreateZExt(val, dst_llvm);
            }
            if (src_ty->bit_width() > dst_ty->bit_width()) {
                return builder_.CreateTrunc(val, dst_llvm);
            }
            return val;
        }
        return val;
    }

    auto append_call_args = [&](const std::vector<const Type*>& param_tys, std::vector<llvm::Value*>& args) {
        if (captured) {
            args.insert(args.end(), captured->args.begin(), captured->args.end());
        } else if (call.args.size() == 1 && param_tys.size() > 1 &&
            sema_.expr_types.at(call.args[0].get())->is_tuple()) {
            const Type* tup_ty = sema_.expr_types.at(call.args[0].get());
            llvm::Value* tup = emit_expr(call.args[0].get(), fctx);
            for (size_t i = 0; i < param_tys.size(); ++i) {
                llvm::Value* ev = builder_.CreateExtractValue(tup, static_cast<unsigned>(i));
                if (param_tys[i]->is_interface() && tup_ty->tuple_elems[i] != param_tys[i]) {
                    ev = emit_box_interface(ev, tup_ty->tuple_elems[i], param_tys[i], fctx, call.args[0]->span);
                }
                args.push_back(ev);
            }
        } else {
            for (const auto& arg : call.args) {
                args.push_back(emit_expr(arg.get(), fctx));
            }
        }
    };

    if (rc.kind == ResolvedCall::Kind::InterfaceCall) {
        llvm::Value* iface_val = captured ? captured->receiver
                                        : emit_call_receiver(call_receiver(call, rc), rc, fctx);
        llvm::Value* itab = builder_.CreateExtractValue(iface_val, 0, "iface.itab");
        llvm::Value* data = builder_.CreateExtractValue(iface_val, 1, "iface.data");

        llvm::Value* is_nil = builder_.CreateICmpEQ(
            itab, llvm::ConstantPointerNull::get(ptr_ty_), "iface.is_nil");
        auto* panic_bb = llvm::BasicBlock::Create(*ctx_, "iface.panic", fctx.fn);
        auto* ok_bb = llvm::BasicBlock::Create(*ctx_, "iface.ok", fctx.fn);
        builder_.CreateCondBr(is_nil, panic_bb, ok_bb);
        builder_.SetInsertPoint(panic_bb);
        builder_.CreateCall(nil_iface_panic_, {site_location(fctx, fctx.cur_span)});
        builder_.CreateUnreachable();
        builder_.SetInsertPoint(ok_bb);

        llvm::Value* fn_slot = builder_.CreateConstInBoundsGEP1_64(
            ptr_ty_, itab, 1 + rc.iface_method_index, "iface.fn_slot");
        llvm::Value* fn_ptr = builder_.CreateLoad(ptr_ty_, fn_slot, "iface.fn");

        const InterfaceMethodSig& msig = rc.iface_type->interface_info->methods[rc.iface_method_index];
        std::vector<llvm::Type*> param_llvm{ptr_ty_};
        for (const Type* pt : msig.params) {
            param_llvm.push_back(to_llvm_type(pt));
        }
        auto* fty = llvm::FunctionType::get(to_llvm_type(msig.return_type), param_llvm, false);
        std::vector<llvm::Value*> args{data};
        append_call_args(msig.params, args);

        llvm::Value* call_res = builder_.CreateCall(fty, fn_ptr, args);
        const Type* ret_ty = sema_.expr_types.at(call_expr);
        record_temp_root(fctx, call_expr, ret_ty, call_res);
        return call_res;
    }

    if (rc.kind == ResolvedCall::Kind::ClosureCall) {
        const Type* callee_ty = sema_.expr_types.at(call.callee.get());
        llvm::Value* clos = captured ? captured->receiver
                                    : emit_call_receiver(call_receiver(call, rc), rc, fctx);
        llvm::Value* fn_ptr = builder_.CreateExtractValue(clos, 0, "clos.fn");
        llvm::Value* env_ptr = builder_.CreateExtractValue(clos, 1, "clos.env");

        std::vector<llvm::Type*> param_llvm{ptr_ty_};
        for (const Type* pt : callee_ty->func_params) {
            param_llvm.push_back(to_llvm_type(pt));
        }
        auto* fty = llvm::FunctionType::get(to_llvm_type(callee_ty->func_return), param_llvm, false);

        std::vector<llvm::Value*> args{env_ptr};
        append_call_args(callee_ty->func_params, args);

        llvm::Value* call_res = builder_.CreateCall(fty, fn_ptr, args);
        const Type* ret_ty = sema_.expr_types.at(call_expr);
        record_temp_root(fctx, call_expr, ret_ty, call_res);
        return call_res;
    }

    std::vector<llvm::Value*> args;
    if (rc.kind == ResolvedCall::Kind::Method) {
        args.push_back(captured ? captured->receiver
                                : emit_call_receiver(call_receiver(call, rc), rc, fctx));
    }

    const FuncSig& sig = sema_.func_sigs.at(rc.func);
    append_call_args(sig.params, args);
    if (sig.track_caller) {
        args.push_back(location());
    }

    llvm::Function* callee_fn = get_llvm_func(rc.func);
    llvm::Value* call_res = builder_.CreateCall(callee_fn, args);
    const Type* ret_ty = sema_.expr_types.at(call_expr);
    record_temp_root(fctx, call_expr, ret_ty, call_res);
    return call_res;
}

} // namespace baf_lang::codegen_detail
