#include "codegen/llvm_codegen_internal.hpp"

#include <format>

namespace baf_lang::codegen_detail {

void CodegenImpl::init_builtin_types() {
    ptr_ty_ = llvm::PointerType::get(*ctx_, 0);
    i8_ty_ = llvm::Type::getInt8Ty(*ctx_);
    i16_ty_ = llvm::Type::getInt16Ty(*ctx_);
    i32_ty_ = llvm::Type::getInt32Ty(*ctx_);
    i64_ty_ = llvm::Type::getInt64Ty(*ctx_);
    f32_ty_ = llvm::Type::getFloatTy(*ctx_);
    f64_ty_ = llvm::Type::getDoubleTy(*ctx_);
    bool_ty_ = llvm::Type::getInt1Ty(*ctx_);
    void_ty_ = llvm::Type::getVoidTy(*ctx_);

    // { ptr data, i64 len }
    baf_string_ty_ = llvm::StructType::create(*ctx_, {ptr_ty_, i64_ty_}, "BafString");
    // { ptr data, i64 len, i64 cap }
    baf_slice_ty_ = llvm::StructType::create(*ctx_, {ptr_ty_, i64_ty_, i64_ty_}, "BafSlice");
    // { ptr map, i64 index }
    baf_map_iter_ty_ = llvm::StructType::create(*ctx_, {ptr_ty_, i64_ty_}, "BafMapIter");
    // { ptr name, i64 size, i64 ptr_count, ptr offsets, ptr trace_fn, ptr finalize_fn, ptr eq_fn }
    baf_type_desc_ty_ = llvm::StructType::create(
        *ctx_, {ptr_ty_, i64_ty_, i64_ty_, ptr_ty_, ptr_ty_, ptr_ty_, ptr_ty_}, "BafTypeDesc");
    // { ptr type_info, ptr data }
    baf_iface_ty_ = llvm::StructType::create(*ctx_, {ptr_ty_, ptr_ty_}, "BafInterface");
    // { i64 tag, i64 i64_val, double f64_val, ptr str_data }
    baf_fmt_arg_ty_ = llvm::StructType::create(*ctx_, {i64_ty_, i64_ty_, f64_ty_, ptr_ty_}, "BafFmtArg");
    // { ptr desc, ptr cur, ptr end }
    baf_gc_fast_ty_ = llvm::StructType::create(*ctx_, {ptr_ty_, ptr_ty_, ptr_ty_}, "BafGcFastAlloc");
    // { ptr fn_ptr, ptr env_ptr }
    baf_closure_ty_ = llvm::StructType::create(*ctx_, {ptr_ty_, ptr_ty_}, "BafClosure");
    // { ptr next, ptr thunk, ptr env }
    baf_defer_node_ty_ = llvm::StructType::create(*ctx_, {ptr_ty_, ptr_ty_, ptr_ty_}, "BafDeferNode");
}

void CodegenImpl::declare_runtime_functions() {
    auto decl_fn = [&](const char* name, llvm::Type* ret, std::vector<llvm::Type*> params) {
        auto* fty = llvm::FunctionType::get(ret, params, false);
        return mod_->getOrInsertFunction(name, fty);
    };
    rt_init_ = decl_fn("baf_rt_init", void_ty_, {});
    rt_shutdown_ = decl_fn("baf_rt_shutdown", void_ty_, {});
    os_init_args_ = decl_fn("baf_os_init_args", void_ty_, {ptr_ty_});
    task_init_ = decl_fn("baf_task_init", void_ty_, {ptr_ty_, i64_ty_});
    gc_register_globals_ = decl_fn("baf_gc_register_globals", void_ty_, {ptr_ty_, i64_ty_});
    task_spawn_scoped_ = decl_fn("baf_task_spawn_scoped", void_ty_, {ptr_ty_, ptr_ty_, i64_ty_});
    task_spawn_child_ = decl_fn("baf_task_spawn_child", void_ty_, {ptr_ty_, ptr_ty_, ptr_ty_, ptr_ty_, i64_ty_});
    task_safepoint_ = decl_fn("baf_task_safepoint", void_ty_, {});
    task_drain_ = decl_fn("baf_task_drain", void_ty_, {});
    task_block_begin_ = decl_fn("baf_task_block_begin", void_ty_, {});
    task_block_end_ = decl_fn("baf_task_block_end", void_ty_, {});
    gc_top_slot_ = decl_fn("baf_gc_top_slot", ptr_ty_, {});
    rt_exit_ = decl_fn("baf_sys_exit", void_ty_, {i64_ty_});
    sys_write_ = decl_fn("baf_sys_write", i64_ty_, {i64_ty_, ptr_ty_, i64_ty_});
    rt_memcmp_ = decl_fn("baf_rt_memcmp", i32_ty_, {ptr_ty_, ptr_ty_, i64_ty_});
    rt_str_switch_short_ = decl_fn("baf_str_switch_short", i32_ty_, {ptr_ty_, i64_ty_, ptr_ty_, i64_ty_});
    rt_str_switch_long_ = decl_fn("baf_str_switch_long", i32_ty_, {ptr_ty_, i64_ty_, ptr_ty_, i64_ty_});
    gc_push_frame_ = decl_fn("baf_gc_push_frame", void_ty_, {ptr_ty_});
    gc_pop_frame_ = decl_fn("baf_gc_pop_frame", void_ty_, {ptr_ty_});
    gc_alloc_ = decl_fn("baf_gc_alloc", ptr_ty_, {ptr_ty_});
    gc_alloc_slow_ = decl_fn("baf_gc_alloc_slow", ptr_ty_, {ptr_ty_});
    if (auto* f = llvm::dyn_cast<llvm::Function>(gc_alloc_slow_.getCallee())) {
        f->addFnAttr(llvm::Attribute::Cold);
        f->addFnAttr(llvm::Attribute::NoUnwind);
    }
    gc_top_global_ = new llvm::GlobalVariable(
        *mod_, ptr_ty_, false, llvm::GlobalValue::ExternalLinkage, nullptr, "baf_gc_top");
    gc_fast_global_ = new llvm::GlobalVariable(
        *mod_, baf_gc_fast_ty_, false, llvm::GlobalValue::ExternalLinkage, nullptr, "baf_gc_fast");

    slice_make_into_ = decl_fn("baf_slice_make_into", void_ty_, {ptr_ty_, i64_ty_, i64_ty_, ptr_ty_});
    slice_append_into_ = decl_fn("baf_slice_append_into", void_ty_, {ptr_ty_, ptr_ty_, ptr_ty_, ptr_ty_});
    str_from_bytes_into_ = decl_fn("baf_str_from_bytes_into", void_ty_, {ptr_ty_, ptr_ty_, ptr_ty_});
    bytes_from_str_into_ = decl_fn("baf_bytes_from_str_into", void_ty_, {ptr_ty_, ptr_ty_, ptr_ty_});
    str_concat_into_ = decl_fn("baf_str_concat_into", void_ty_, {ptr_ty_, ptr_ty_, ptr_ty_, ptr_ty_});
    slice_copy_ = decl_fn("baf_slice_copy", i64_ty_, {ptr_ty_, ptr_ty_, i64_ty_, i64_ty_});
    bounds_check_ = decl_fn("baf_rt_bounds_check", void_ty_, {i64_ty_, i64_ty_});
    slice_bounds_check_ = decl_fn("baf_rt_slice_bounds_check", void_ty_, {i64_ty_, i64_ty_, i64_ty_});
    bounds_panic_ = decl_fn("baf_rt_bounds_panic", void_ty_, {i64_ty_, i64_ty_});
    slice_bounds_panic_ = decl_fn("baf_rt_slice_bounds_panic", void_ty_, {i64_ty_, i64_ty_, i64_ty_});
    nil_iface_panic_ = decl_fn("baf_rt_nil_iface_panic", void_ty_, {});
    nil_ptr_panic_ = decl_fn("baf_rt_nil_ptr_panic", void_ty_, {});
    div_zero_panic_ = decl_fn("baf_rt_div_zero_panic", void_ty_, {});
    neg_shift_panic_ = decl_fn("baf_rt_neg_shift_panic", void_ty_, {});
    rt_ptr_eq_ = decl_fn("baf_rt_ptr_eq", bool_ty_, {ptr_ty_, ptr_ty_});
    rt_iface_eq_ = decl_fn("baf_rt_iface_eq", bool_ty_, {ptr_ty_, ptr_ty_, ptr_ty_, ptr_ty_, bool_ty_});
    for (llvm::FunctionCallee fc :
         {bounds_panic_, slice_bounds_panic_, nil_iface_panic_,
          nil_ptr_panic_, div_zero_panic_, neg_shift_panic_}) {
        if (auto* f = llvm::dyn_cast<llvm::Function>(fc.getCallee())) {
            f->addFnAttr(llvm::Attribute::NoReturn);
            f->addFnAttr(llvm::Attribute::Cold);
            f->addFnAttr(llvm::Attribute::NoUnwind);
        }
    }

    map_make_ = decl_fn("baf_map_make", ptr_ty_, {ptr_ty_, ptr_ty_, bool_ty_, i64_ty_});
    map_len_ = decl_fn("baf_map_len", i64_ty_, {ptr_ty_});
    map_get_ = decl_fn("baf_map_get", bool_ty_, {ptr_ty_, ptr_ty_, ptr_ty_, i64_ty_});
    map_set_ = decl_fn("baf_map_set", void_ty_, {ptr_ty_, ptr_ty_, ptr_ty_});
    map_find_or_insert_ = decl_fn("baf_map_find_or_insert", ptr_ty_, {ptr_ty_, ptr_ty_});
    map_delete_ = decl_fn("baf_map_delete", void_ty_, {ptr_ty_, ptr_ty_});
    map_iter_init_into_ = decl_fn("baf_map_iter_init_into", void_ty_, {ptr_ty_, ptr_ty_});
    map_iter_next_ = decl_fn("baf_map_iter_next", bool_ty_, {ptr_ty_, ptr_ty_, ptr_ty_});

    rt_test_begin_ = decl_fn("baf_rt_test_begin", void_ty_, {i64_ty_});
    rt_test_start_ = decl_fn("baf_rt_test_start", void_ty_, {ptr_ty_});
    rt_test_end_ = decl_fn("baf_rt_test_end", void_ty_, {ptr_ty_, bool_ty_});
    rt_test_summary_ = decl_fn("baf_rt_test_summary", i32_ty_, {});
    rt_printf_ = decl_fn("baf_rt_printf", void_ty_, {ptr_ty_, i64_ty_, ptr_ty_, i64_ty_});
    rt_sprintf_ = decl_fn("baf_rt_sprintf", baf_string_ty_, {ptr_ty_, i64_ty_, ptr_ty_, i64_ty_});
    rt_panic_str_ = decl_fn("baf_rt_panic_str", void_ty_, {ptr_ty_, i64_ty_});
    rt_panic_arg_ = decl_fn("baf_rt_panic_arg", void_ty_, {ptr_ty_});
    for (llvm::FunctionCallee fc : {rt_panic_str_, rt_panic_arg_}) {
        if (auto* f = llvm::dyn_cast<llvm::Function>(fc.getCallee())) {
            f->addFnAttr(llvm::Attribute::NoReturn);
            f->addFnAttr(llvm::Attribute::Cold);
            f->addFnAttr(llvm::Attribute::NoUnwind);
        }
    }
}

void CodegenImpl::declare_struct_types() {
    for (const auto& p_sema : sema_.packages) {
        for (const auto& [name, ty] : p_sema.named_structs) {
            auto* st = llvm::StructType::create(
                *ctx_, std::format("baf.struct.p{}.{}", p_sema.id, name));
            struct_llvm_types_.emplace(ty, st);
        }
    }
    size_t mono_idx = 0;
    for (const auto& ms : sema_.mono_structs) {
        auto* st = llvm::StructType::create(
            *ctx_, std::format("baf.mono_struct.p{}.{}.{}", ms.pkg_id, ms.type->name, mono_idx++));
        struct_llvm_types_.emplace(ms.type, st);
    }
    for (const auto& p_sema : sema_.packages) {
        for (const auto& [name, ty] : p_sema.named_structs) {
            const StructInfo* info = ty->struct_info;
            std::vector<llvm::Type*> field_tys;
            field_tys.reserve(info->fields.size());
            for (const auto& f : info->fields) {
                field_tys.push_back(to_llvm_type(f.type));
            }
            struct_llvm_types_.at(ty)->setBody(field_tys, false);
        }
    }
    for (const auto& ms : sema_.mono_structs) {
        const StructInfo* info = ms.type->struct_info;
        std::vector<llvm::Type*> field_tys;
        field_tys.reserve(info->fields.size());
        for (const auto& f : info->fields) {
            field_tys.push_back(to_llvm_type(f.type));
        }
        struct_llvm_types_.at(ms.type)->setBody(field_tys, false);
    }
}

llvm::Type* CodegenImpl::to_llvm_type(const Type* ty) const {
    if (ty == nullptr) return void_ty_;
    switch (ty->kind) {
    case TypeKind::Void: return void_ty_;
    case TypeKind::Bool: return bool_ty_;
    case TypeKind::I8:
    case TypeKind::U8: return i8_ty_;
    case TypeKind::I16:
    case TypeKind::U16: return i16_ty_;
    case TypeKind::I32:
    case TypeKind::U32: return i32_ty_;
    case TypeKind::I64:
    case TypeKind::U64: return i64_ty_;
    case TypeKind::F32: return f32_ty_;
    case TypeKind::F64: return f64_ty_;
    case TypeKind::String: return baf_string_ty_;
    case TypeKind::Slice: return baf_slice_ty_;
    case TypeKind::Nil:
    case TypeKind::Pointer:
    case TypeKind::Map: return ptr_ty_;
    case TypeKind::Struct: return struct_llvm_types_.at(ty);
    case TypeKind::Func: return baf_closure_ty_;
    case TypeKind::Tuple: {
        std::vector<llvm::Type*> elems;
        elems.reserve(ty->tuple_elems.size());
        for (const Type* el : ty->tuple_elems) {
            elems.push_back(to_llvm_type(el));
        }
        return llvm::StructType::get(*ctx_, elems, false);
    }
    case TypeKind::Interface:
    case TypeKind::Any: return baf_iface_ty_;
    }
    return void_ty_;
}

llvm::Constant* CodegenImpl::create_global_string(std::string_view text, const llvm::Twine& name) {
    llvm::Constant* init = llvm::ConstantDataArray::getString(*ctx_, text, true);
    auto* gv = new llvm::GlobalVariable(
        *mod_, init->getType(), true, llvm::GlobalValue::PrivateLinkage, init, name);
    gv->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
    return gv;
}

std::string CodegenImpl::mangle_func_name(size_t pkg_id, const FuncDecl& fn) const {
    if (auto mit = sema_.mono_mangled_names.find(&fn); mit != sema_.mono_mangled_names.end()) {
        return mit->second;
    }
    if (fn.is_extern) {
        return fn.name;
    }
    if (fn.receiver.has_value()) {
        const FuncSig& sig = sema_.func_sigs.at(&fn);
        const Type* base = sig.receiver_type->is_pointer() ? sig.receiver_type->elem : sig.receiver_type;
        return std::format("baf_m_p{}_{}_{}", pkg_id, base->struct_info->name, fn.name);
    }
    return std::format("baf_fn_p{}_{}", pkg_id, fn.name);
}

void CodegenImpl::declare_globals() {
    for (const PackageView& pkg : packages_) {
        auto& pkg_globals = globals_[pkg.id];
        for (const File* f : pkg.files) {
            for (const auto& decl : f->decls) {
                if (const auto* vd = std::get_if<VarDecl>(&decl.node)) {
                    const Type* ty = sema_.global_var_types.at(vd);
                    llvm::Type* lty = to_llvm_type(ty);
                    llvm::Constant* init = llvm::Constant::getNullValue(lty);
                    if (vd->init) {
                        if (auto* c = try_eval_const_expr(vd->init.get(), ty)) {
                            init = c;
                        }
                    }
                    auto* gv = new llvm::GlobalVariable(
                        *mod_, lty, false, llvm::GlobalValue::InternalLinkage,
                        init, std::format("baf_g_p{}_{}", pkg.id, vd->name));
                    pkg_globals.emplace(vd->name, VarStorage{ty, gv, false, false, 0, 0});
                } else if (const auto* cd = std::get_if<ConstDecl>(&decl.node)) {
                    const Type* ty = sema_.global_const_types.at(cd);
                    llvm::Type* lty = to_llvm_type(ty);
                    llvm::Constant* init = llvm::Constant::getNullValue(lty);
                    if (cd->init) {
                        if (auto* c = try_eval_const_expr(cd->init.get(), ty)) {
                            init = c;
                        }
                    }
                    auto* gv = new llvm::GlobalVariable(
                        *mod_, lty, true, llvm::GlobalValue::InternalLinkage,
                        init, std::format("baf_c_p{}_{}", pkg.id, cd->name));
                    pkg_globals.emplace(cd->name, VarStorage{ty, gv, false, false, 0, 0});
                }
            }
        }
    }
}

llvm::Constant* CodegenImpl::try_eval_const_expr(const Expr* e, const Type* ty) {
    if (!e || !ty) return nullptr;
    if (ty->is_any()) {
        if (const auto* call = std::get_if<CallExpr>(&e->node)) {
            const ResolvedCall& rc = sema_.calls.at(call);
            if (rc.kind == ResolvedCall::Kind::Conversion && rc.conversion_target->is_any()) {
                e = call->args[0].get();
            }
        }
        if (std::holds_alternative<NilExpr>(e->node)) {
            return llvm::Constant::getNullValue(baf_iface_ty_);
        }
        const ConstVal& value = sema_.comptime_expr_values.at(e);
        llvm::Constant* data = emit_const_val(value);
        auto* payload = new llvm::GlobalVariable(*mod_, data->getType(), true,
                                                 llvm::GlobalValue::PrivateLinkage, data, ".any.payload");
        return llvm::ConstantStruct::get(baf_iface_ty_, {get_or_create_type_desc(value.type), payload});
    }
    if (const auto* il = std::get_if<IntLitExpr>(&e->node)) {
        if (ty->is_float()) return llvm::ConstantFP::get(to_llvm_type(ty), static_cast<double>(il->value));
        return llvm::ConstantInt::get(to_llvm_type(ty), il->value, ty->is_signed());
    }
    if (const auto* fl = std::get_if<FloatLitExpr>(&e->node)) {
        return llvm::ConstantFP::get(to_llvm_type(ty), fl->value);
    }
    if (const auto* bl = std::get_if<BoolLitExpr>(&e->node)) {
        return llvm::ConstantInt::get(bool_ty_, bl->value ? 1 : 0);
    }
    if (std::holds_alternative<NilExpr>(e->node)) {
        if (ty->is_slice()) return llvm::Constant::getNullValue(baf_slice_ty_);
        if (ty->is_func()) return llvm::Constant::getNullValue(baf_closure_ty_);
        if (ty->is_interface()) return llvm::Constant::getNullValue(baf_iface_ty_);
        return llvm::ConstantPointerNull::get(ptr_ty_);
    }
    if (auto fvit = sema_.func_values.find(e); fvit != sema_.func_values.end()) {
        llvm::Function* wrap = get_or_create_fn_wrapper(fvit->second);
        return llvm::ConstantStruct::get(
            baf_closure_ty_, {wrap, llvm::ConstantPointerNull::get(ptr_ty_)});
    }
    if (const auto* sl = std::get_if<StringLitExpr>(&e->node)) {
        llvm::Constant* str_ptr = create_global_string(sl->value, ".str");
        return llvm::ConstantStruct::get(
            baf_string_ty_,
            {str_ptr, llvm::ConstantInt::get(i64_ty_, static_cast<uint64_t>(sl->value.size()))});
    }
    if (const auto* un = std::get_if<UnaryExpr>(&e->node)) {
        auto* inner = try_eval_const_expr(un->operand.get(), ty);
        if (!inner) return nullptr;
        if (un->op == TokenKind::Minus) {
            if (ty->is_float()) {
                llvm::APFloat apf = llvm::cast<llvm::ConstantFP>(inner)->getValueAPF();
                apf.changeSign();
                return llvm::ConstantFP::get(*ctx_, apf);
            }
            return llvm::ConstantExpr::getNeg(inner);
        }
        if (un->op == TokenKind::Plus) return inner;
    }
    return nullptr;
}

llvm::Function* CodegenImpl::get_or_create_fn_wrapper(const FuncDecl* fn) {
    if (auto it = fn_wrappers_.find(fn); it != fn_wrappers_.end()) {
        return it->second;
    }
    llvm::Function* target = get_llvm_func(fn);
    const FuncSig& sig = sema_.func_sigs.at(fn);
    std::vector<llvm::Type*> param_tys;
    param_tys.push_back(ptr_ty_); // unused %env
    for (const Type* p : sig.params) {
        param_tys.push_back(to_llvm_type(p));
    }
    auto* wrap_fty = llvm::FunctionType::get(to_llvm_type(sig.return_type), param_tys, false);
    auto* wrap = llvm::Function::Create(
        wrap_fty, llvm::Function::InternalLinkage,
        std::format("__baf_fnwrap_{}_{}", target->getName().str(), wrapper_counter_++), *mod_);

    llvm::IRBuilderBase::InsertPointGuard guard(builder_);
    auto* bb = llvm::BasicBlock::Create(*ctx_, "entry", wrap);
    builder_.SetInsertPoint(bb);
    std::vector<llvm::Value*> fwd_args;
    fwd_args.reserve(sig.params.size());
    auto ait = wrap->arg_begin();
    ++ait; // skip %env
    for (; ait != wrap->arg_end(); ++ait) {
        fwd_args.push_back(&*ait);
    }
    llvm::Value* res = builder_.CreateCall(target, fwd_args);
    if (sig.return_type->is_void()) {
        builder_.CreateRetVoid();
    } else {
        builder_.CreateRet(res);
    }
    fn_wrappers_.emplace(fn, wrap);
    return wrap;
}

llvm::Function* CodegenImpl::get_llvm_func(const FuncDecl* fn) {
    if (auto it = llvm_funcs_.find(fn); it != llvm_funcs_.end()) {
        return it->second;
    }
    const FuncSig& sig = sema_.func_sigs.at(fn);
    std::vector<llvm::Type*> param_tys;
    if (sig.receiver_type != nullptr) {
        param_tys.push_back(to_llvm_type(sig.receiver_type));
    }
    for (const Type* p : sig.params) {
        param_tys.push_back(to_llvm_type(p));
    }
    llvm::Type* ret_ty = to_llvm_type(sig.return_type);
    auto* fty = llvm::FunctionType::get(ret_ty, param_tys, false);
    std::string name = mangle_func_name(sig.pkg_id, *fn);
    if (fn->is_extern) {
        if (auto* existing = mod_->getFunction(name); existing && existing->getFunctionType() == fty) {
            llvm_funcs_.emplace(fn, existing);
            return existing;
        }
    }
    auto linkage = fn->is_extern ? llvm::Function::ExternalLinkage
                                 : llvm::Function::InternalLinkage;
    auto* lfn = llvm::Function::Create(fty, linkage, name, *mod_);
    llvm_funcs_.emplace(fn, lfn);
    if (!fn->is_extern && !fn->is_intrinsic) {
        pending_funcs_.emplace_back(sig.pkg_id, fn);
    }
    return lfn;
}

} // namespace baf_lang::codegen_detail
