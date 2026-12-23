#include "codegen/llvm_codegen_internal.hpp"

#include <llvm/Target/TargetMachine.h>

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
    // { ptr name, i64 size, i64 ptr_count, ptr offsets, ptr eq_fn, ptr itabs }
    baf_type_desc_ty_ = llvm::StructType::create(
        *ctx_, {ptr_ty_, i64_ty_, i64_ty_, ptr_ty_, ptr_ty_, ptr_ty_}, "BafTypeDesc");
    // { ptr type_info, ptr data }
    baf_iface_ty_ = llvm::StructType::create(*ctx_, {ptr_ty_, ptr_ty_}, "BafInterface");
    // { i64 tag, i64 i64_val, double f64_val, ptr str_data }
    baf_fmt_arg_ty_ = llvm::StructType::create(*ctx_, {i64_ty_, i64_ty_, f64_ty_, ptr_ty_}, "BafFmtArg");
    // { ptr desc, ptr cur, ptr end }
    baf_gc_fast_ty_ = llvm::StructType::create(*ctx_, {ptr_ty_, ptr_ty_, ptr_ty_}, "BafGcFastAlloc");
    // { ptr fn_ptr, ptr env_ptr }
    baf_closure_ty_ = llvm::StructType::create(*ctx_, {ptr_ty_, ptr_ty_}, "BafClosure");
    // { BafString file, BafString function, i32 line, i32 column }, the layout of source.Location
    baf_location_ty_ = llvm::StructType::create(
        *ctx_, {baf_string_ty_, baf_string_ty_, i32_ty_, i32_ty_}, "BafLocation");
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
    gc_configure_ = decl_fn("baf_gc_configure", void_ty_, {i64_ty_, i64_ty_});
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
    slice_grow_into_ = decl_fn("baf_slice_grow_into", void_ty_, {ptr_ty_, ptr_ty_, i64_ty_, ptr_ty_});
    slice_append_slice_into_ =
        decl_fn("baf_slice_append_slice_into", void_ty_, {ptr_ty_, ptr_ty_, ptr_ty_, i64_ty_, ptr_ty_});
    str_from_bytes_into_ = decl_fn("baf_str_from_bytes_into", void_ty_, {ptr_ty_, ptr_ty_, ptr_ty_});
    bytes_from_str_into_ = decl_fn("baf_bytes_from_str_into", void_ty_, {ptr_ty_, ptr_ty_, ptr_ty_});
    str_concat_into_ = decl_fn("baf_str_concat_into", void_ty_, {ptr_ty_, ptr_ty_, ptr_ty_, ptr_ty_});
    slice_copy_ = decl_fn("baf_slice_copy", i64_ty_, {ptr_ty_, ptr_ty_, i64_ty_, i64_ty_});
    // Each check panic takes the location of the check last.
    bounds_panic_ = decl_fn("baf_rt_bounds_panic", void_ty_, {i64_ty_, i64_ty_, ptr_ty_});
    slice_bounds_panic_ = decl_fn("baf_rt_slice_bounds_panic", void_ty_, {i64_ty_, i64_ty_, i64_ty_, ptr_ty_});
    nil_iface_panic_ = decl_fn("baf_rt_nil_iface_panic", void_ty_, {ptr_ty_});
    nil_ptr_panic_ = decl_fn("baf_rt_nil_ptr_panic", void_ty_, {ptr_ty_});
    div_zero_panic_ = decl_fn("baf_rt_div_zero_panic", void_ty_, {ptr_ty_});
    neg_shift_panic_ = decl_fn("baf_rt_neg_shift_panic", void_ty_, {ptr_ty_});
    range_iter_panic_ = decl_fn("baf_rt_range_iter_panic", void_ty_, {i64_ty_, ptr_ty_});
    rt_ptr_eq_ = decl_fn("baf_rt_ptr_eq", bool_ty_, {ptr_ty_, ptr_ty_});
    rt_iface_eq_ = decl_fn("baf_rt_iface_eq", bool_ty_, {ptr_ty_, ptr_ty_, ptr_ty_, ptr_ty_, bool_ty_});
    rt_itab_find_ = decl_fn("baf_rt_itab_find", i64_ty_, {ptr_ty_, ptr_ty_});
    for (llvm::FunctionCallee fc :
         {bounds_panic_, slice_bounds_panic_, nil_iface_panic_,
          nil_ptr_panic_, div_zero_panic_, neg_shift_panic_, range_iter_panic_}) {
        if (auto* f = llvm::dyn_cast<llvm::Function>(fc.getCallee())) {
            f->addFnAttr(llvm::Attribute::NoReturn);
            f->addFnAttr(llvm::Attribute::Cold);
            f->addFnAttr(llvm::Attribute::NoUnwind);
            // Merged calls get line 0 in the debug info, which stack traces show.
            f->addFnAttr(llvm::Attribute::NoMerge);
        }
    }


    rt_test_begin_ = decl_fn("baf_rt_test_begin", void_ty_, {i64_ty_});
    rt_test_end_ = decl_fn("baf_rt_test_end", void_ty_, {ptr_ty_, bool_ty_});
    rt_test_summary_ = decl_fn("baf_rt_test_summary", i32_ty_, {});
    rt_printf_ = decl_fn("baf_rt_printf", void_ty_, {ptr_ty_, i64_ty_, ptr_ty_, i64_ty_});
    rt_sprintf_ = decl_fn("baf_rt_sprintf", baf_string_ty_, {ptr_ty_, i64_ty_, ptr_ty_, i64_ty_});
    rt_printf_any_ = decl_fn("baf_rt_printf_any", void_ty_, {ptr_ty_, i64_ty_, ptr_ty_, ptr_ty_});
    rt_sprintf_any_ = decl_fn("baf_rt_sprintf_any", baf_string_ty_, {ptr_ty_, i64_ty_, ptr_ty_, ptr_ty_});
    rt_panic_str_ = decl_fn("baf_rt_panic_str", void_ty_, {ptr_ty_, i64_ty_, ptr_ty_});
    rt_panic_arg_ = decl_fn("baf_rt_panic_arg", void_ty_, {ptr_ty_, ptr_ty_});
    for (llvm::FunctionCallee fc : {rt_panic_str_, rt_panic_arg_}) {
        if (auto* f = llvm::dyn_cast<llvm::Function>(fc.getCallee())) {
            f->addFnAttr(llvm::Attribute::NoReturn);
            f->addFnAttr(llvm::Attribute::Cold);
            f->addFnAttr(llvm::Attribute::NoUnwind);
            // Merged calls get line 0 in the debug info, which stack traces show.
            f->addFnAttr(llvm::Attribute::NoMerge);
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
    for (const auto& p_sema : sema_.packages) {
        for (const auto& [name, ty] : p_sema.named_enums) {
            if (!ty->is_payload_enum()) continue;
            auto* st = llvm::StructType::create(*ctx_, std::format("baf.enum.p{}.{}", p_sema.id, name));
            struct_llvm_types_.emplace(ty, st);
        }
    }
    size_t mono_idx = 0;
    for (const auto& ms : sema_.mono_structs) {
        auto* st = llvm::StructType::create(
            *ctx_, std::format("baf.mono_struct.p{}.{}.{}", ms.pkg_id, ms.type->name, mono_idx++));
        struct_llvm_types_.emplace(ms.type, st);
    }
    for (const auto& me : sema_.mono_enums) {
        auto* st = llvm::StructType::create(
            *ctx_, std::format("baf.mono_enum.p{}.{}.{}", me.pkg_id, me.type->name, mono_idx++));
        struct_llvm_types_.emplace(me.type, st);
    }
    for (const auto& p_sema : sema_.packages) {
        for (const auto& [name, ty] : p_sema.named_structs) {
            const StructInfo* info = ty->struct_info;
            std::vector<llvm::Type*> field_tys;
            field_tys.reserve(info->fields.size());
            for (const auto& f : info->fields) {
                field_tys.push_back(to_llvm_type(f.type));
            }
            if (info->is_vector) field_tys = {llvm::FixedVectorType::get(i8_ty_, 16)};
            struct_llvm_types_.at(ty)->setBody(field_tys, info->is_packed);
        }
    }
    for (const auto& p_sema : sema_.packages) {
        for (const auto& [name, ty] : p_sema.named_enums) {
            if (!ty->is_payload_enum()) continue;
            std::vector<llvm::Type*> field_tys;
            for (const auto& f : ty->struct_info->fields) {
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
        struct_llvm_types_.at(ms.type)->setBody(field_tys, info->is_packed);
    }
    for (const auto& me : sema_.mono_enums) {
        std::vector<llvm::Type*> field_tys;
        for (const auto& f : me.type->struct_info->fields) {
            field_tys.push_back(to_llvm_type(f.type));
        }
        struct_llvm_types_.at(me.type)->setBody(field_tys, false);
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
    case TypeKind::Array: return llvm::ArrayType::get(to_llvm_type(ty->elem), ty->array_len);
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

// Reports whether fn has one definition that the prebuilt runtime shares with
// programs. Each program has its own instances of generic functions.
bool CodegenImpl::is_shared_runtime(size_t pkg_id, const FuncDecl& fn) const {
    return runtime_code_ != RuntimeCode::Whole && !sema_.mono_mangled_names.contains(&fn) &&
           sema_.packages[pkg_id].std_package_path == "runtime";
}

std::string CodegenImpl::mangle_func_name(size_t pkg_id, const FuncDecl& fn) const {
    if (auto mit = sema_.mono_mangled_names.find(&fn); mit != sema_.mono_mangled_names.end()) {
        return mit->second;
    }
    if (fn.is_extern || fn.is_exported) {
        return fn.name;
    }
    if (fn.receiver.has_value()) {
        const FuncSig& sig = sema_.func_sigs.at(&fn);
        const Type* base = sig.receiver_type->is_pointer() ? sig.receiver_type->elem : sig.receiver_type;
        if (is_shared_runtime(pkg_id, fn)) return std::format("baf_rt.{}.{}", base->name, fn.name);
        return std::format("baf_m_p{}_{}_{}", pkg_id, base->name, fn.name);
    }
    if (is_shared_runtime(pkg_id, fn)) return std::format("baf_rt.{}", fn.name);
    return std::format("baf_fn_p{}_{}", pkg_id, fn.name);
}

llvm::GlobalVariable* CodegenImpl::static_object(const StaticObject& object) {
    if (auto it = static_objects_.find(&object); it != static_objects_.end()) return it->second;
    llvm::Constant* init = nullptr;
    if (object.kind == StaticObject::Kind::Map) {
        // An empty map, which emit_static_maps fills.
        const Type* map_ptr = sema_.func_sigs.at(sema_.map_funcs.at(object.init.type).init).params[0];
        init = llvm::Constant::getNullValue(to_llvm_type(map_ptr->elem));
        static_maps_.push_back(&object);
    } else {
        init = emit_const_val(object.init);
    }
    if (mod_->getDataLayout().getTypeAllocSize(init->getType()).isZero()) {
        // Distinct objects need distinct addresses, as in declare_globals.
        init = llvm::Constant::getNullValue(llvm::ArrayType::get(i8_ty_, 1));
    }
    auto* gv = new llvm::GlobalVariable(*mod_, init->getType(), object.kind == StaticObject::Kind::Boxed,
                                        llvm::GlobalValue::InternalLinkage,
                                        init, "baf_attr_object");
    static_objects_.emplace(&object, gv);
    return gv;
}

bool CodegenImpl::emit_static_maps() {
    if (static_init_ == nullptr || emitted_static_maps_ == static_maps_.size()) return false;
    // Entries can hold further maps, which this adds.
    for (; emitted_static_maps_ < static_maps_.size(); ++emitted_static_maps_) {
        const StaticObject& object = *static_maps_[emitted_static_maps_];
        const FuncDecl* init = sema_.map_funcs.at(object.init.type).init;
        const Type* entry_type = sema_.func_sigs.at(init).params[1]->elem;
        auto* entry_llvm = struct_llvm_types_.at(entry_type);
        const auto& fields = object.init.struct_fields;
        std::vector<llvm::Constant*> entries;
        for (size_t i = 0; i < fields.size(); i += 2) {
            entries.push_back(
                llvm::ConstantStruct::get(entry_llvm, {emit_const_val(fields[i]), emit_const_val(fields[i + 1])}));
        }
        auto* data = llvm::ConstantArray::get(llvm::ArrayType::get(entry_llvm, entries.size()), entries);
        auto* gv = new llvm::GlobalVariable(*mod_, data->getType(), true, llvm::GlobalValue::PrivateLinkage, data,
                                            "baf_attr_entries");
        auto* count = llvm::ConstantInt::get(i64_ty_, entries.size());
        llvm::Function* fn = get_llvm_func(init);
        llvm::IRBuilderBase::InsertPointGuard guard(builder_);
        builder_.SetInsertPoint(static_init_->getTerminator());
        builder_.CreateCall(fn, {static_object(object), llvm::ConstantStruct::get(baf_slice_ty_, {gv, count, count})});
    }
    return true;
}

llvm::Constant* CodegenImpl::static_address(const ConstVal& value) {
    llvm::Constant* base = static_object(*value.object);
    const llvm::DataLayout& layout = mod_->getDataLayout();
    const Type* type = value.object->init.type;
    uint64_t offset = 0;
    for (const uint32_t index : value.path) {
        if (type->is_array()) {
            type = type->elem;
            offset += index * layout.getTypeAllocSize(to_llvm_type(type)).getFixedValue();
        } else {
            offset += layout.getStructLayout(struct_llvm_types_.at(type))->getElementOffset(index);
            type = type->struct_info->fields[index].type;
        }
    }
    if (offset == 0) return base;
    return llvm::ConstantExpr::getGetElementPtr(i8_ty_, base, llvm::ConstantInt::get(i64_ty_, offset));
}

void CodegenImpl::declare_globals() {
    for (const PackageView& pkg : packages_) {
        auto& pkg_globals = globals_[pkg.id];
        for (const File* f : pkg.files) {
            for (const auto& decl : f->decls) {
                if (const auto* vd = std::get_if<VarDecl>(&decl.node)) {
                    const Type* ty = sema_.global_var_types.at(vd);
                    llvm::Type* lty = to_llvm_type(ty);
                    llvm::Constant* init = emit_global_init(vd->init.get(), ty);
                    if (mod_->getDataLayout().getTypeAllocSize(lty).isZero()) {
                        // Distinct variables need distinct addresses, which the
                        // linker does not keep for empty ones: sentinel errors
                        // such as task.err_canceled() are pointers to them.
                        lty = llvm::ArrayType::get(i8_ty_, 1);
                        init = llvm::Constant::getNullValue(lty);
                    }
                    // Names that start with 'baf_' in std/runtime are symbols that generated code uses.
                    const bool runtime = sema_.packages[pkg.id].std_package_path == "runtime";
                    const bool exported = runtime && vd->name.starts_with("baf_");
                    const bool shared = runtime && runtime_code_ != RuntimeCode::Whole;
                    if (runtime && runtime_code_ == RuntimeCode::Separate) init = nullptr;
                    auto* gv = new llvm::GlobalVariable(
                        *mod_, lty, false,
                        exported || shared ? llvm::GlobalValue::ExternalLinkage : llvm::GlobalValue::InternalLinkage,
                        init, exported ? vd->name
                              : shared ? std::format("baf_rt.var.{}", vd->name)
                                       : std::format("baf_g_p{}_{}", pkg.id, vd->name));
                    if (exported) {
                        if (auto* declared = mod_->getGlobalVariable(vd->name); declared != gv) {
                            declared->replaceAllUsesWith(gv);
                            gv->takeName(declared);
                            // declare_runtime_functions keeps pointers to these.
                            if (gc_top_global_ == declared) gc_top_global_ = gv;
                            if (gc_fast_global_ == declared) gc_fast_global_ = gv;
                            declared->eraseFromParent();
                        }
                    }
                    if (runtime && mod_->getDataLayout().getTypeAllocSize(lty) >= 64) {
                        gv->setAlignment(llvm::Align(64)); // Keep hot tables off shared cache lines.
                    }
                    pkg_globals.emplace(vd->name, VarStorage{ty, gv, false, false, 0, 0});
                } else if (const auto* cd = std::get_if<ConstDecl>(&decl.node)) {
                    const Type* ty = sema_.global_const_types.at(cd);
                    llvm::Type* lty = to_llvm_type(ty);
                    llvm::Constant* init = emit_global_init(cd->init.get(), ty);
                    auto* gv = new llvm::GlobalVariable(
                        *mod_, lty, true, llvm::GlobalValue::InternalLinkage,
                        init, std::format("baf_c_p{}_{}", pkg.id, cd->name));
                    pkg_globals.emplace(cd->name, VarStorage{ty, gv, false, false, 0, 0});
                }
            }
        }
    }
}

llvm::Constant* CodegenImpl::emit_global_init(const Expr* e, const Type* ty) {
    if (e == nullptr) return llvm::Constant::getNullValue(to_llvm_type(ty));
    if (!ty->is_any()) return emit_const_val(sema_.comptime_expr_values.at(e));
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
    note_boxed_type(value.type);
    llvm::Constant* data = emit_const_val(value);
    auto* payload = new llvm::GlobalVariable(*mod_, data->getType(), true,
                                             llvm::GlobalValue::PrivateLinkage, data, ".any.payload");
    return llvm::ConstantStruct::get(baf_iface_ty_, {get_or_create_type_desc(value.type), payload});
}

llvm::Constant* CodegenImpl::location_constant(std::string_view file, std::string_view function, SourceLoc at) {
    std::string_view shown = file;
    if (auto it = sema_.source_paths.find(std::string(file)); it != sema_.source_paths.end()) {
        shown = it->second;
    }
    auto key = std::make_tuple(shown, std::string(function), at.line, at.col);
    if (auto it = locations_.find(key); it != locations_.end()) {
        return it->second;
    }
    auto str = [&](std::string_view text) -> llvm::Constant* {
        llvm::Constant*& data = location_strings_[std::string(text)];
        if (data == nullptr) {
            data = text.empty() ? llvm::ConstantPointerNull::get(ptr_ty_) : create_global_string(text, "__baf_loc_str");
        }
        return llvm::ConstantStruct::get(baf_string_ty_, {data, llvm::ConstantInt::get(i64_ty_, text.size())});
    };
    llvm::Constant* init = llvm::ConstantStruct::get(
        baf_location_ty_, {str(shown), str(function), llvm::ConstantInt::get(i32_ty_, at.line),
                           llvm::ConstantInt::get(i32_ty_, at.col)});
    auto* gv = new llvm::GlobalVariable(*mod_, baf_location_ty_, true, llvm::GlobalValue::PrivateLinkage, init,
                                        "__baf_loc");
    gv->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
    gv->setAlignment(llvm::Align(8));
    locations_.emplace(key, gv);
    return gv;
}

llvm::Constant* CodegenImpl::site_location(const FuncCtx& fctx, SourceSpan span) {
    return location_constant(diag_.file(), fctx.loc_function, span.start);
}

llvm::Value* CodegenImpl::call_location(const FuncCtx& fctx, SourceSpan span) {
    return fctx.caller_loc != nullptr ? fctx.caller_loc : site_location(fctx, span);
}

std::string CodegenImpl::location_function_name(const FuncDecl* fn) const {
    const FuncSig& sig = sema_.func_sigs.at(fn);
    if (sig.receiver_type != nullptr) {
        const Type* base = sig.receiver_type->is_pointer() ? sig.receiver_type->elem : sig.receiver_type;
        return std::format("{}.{}", base->name, fn->name);
    }
    return fn->name;
}

llvm::Constant* CodegenImpl::decl_location(const FuncDecl* fn) {
    return location_constant(sema_.func_sigs.at(fn).source_file, location_function_name(fn), fn->span.start);
}

void CodegenImpl::append_location_arg(const FuncDecl* fn, std::vector<llvm::Value*>& args, llvm::Value* loc) {
    if (fn != nullptr && sema_.func_sigs.at(fn).track_caller) {
        args.push_back(loc != nullptr ? loc : decl_location(fn));
    }
}

llvm::Function* CodegenImpl::get_or_create_fn_wrapper(const FuncDecl* fn, llvm::Constant* loc) {
    const FuncSig& sig = sema_.func_sigs.at(fn);
    // Only a tracked function needs a wrapper for each place it becomes a value.
    if (!sig.track_caller) loc = nullptr;
    const auto key = std::make_pair(fn, loc);
    if (auto it = fn_wrappers_.find(key); it != fn_wrappers_.end()) {
        return it->second;
    }
    llvm::Function* target = get_llvm_func(fn);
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
    fwd_args.reserve(sig.params.size() + 1);
    auto ait = wrap->arg_begin();
    ++ait; // skip %env
    for (; ait != wrap->arg_end(); ++ait) {
        fwd_args.push_back(&*ait);
    }
    append_location_arg(fn, fwd_args, loc);
    llvm::Value* res = builder_.CreateCall(target, fwd_args);
    if (sig.return_type->is_void()) {
        builder_.CreateRetVoid();
    } else {
        builder_.CreateRet(res);
    }
    fn_wrappers_.emplace(key, wrap);
    return wrap;
}

void CodegenImpl::emit_asm_function(const FuncDecl& fn) {
    const bool arm64 = mod_->getTargetTriple().getArch() == llvm::Triple::aarch64;
    std::string text = std::format(".section .text.{0},\"ax\",{1}progbits\n.p2align 4\n.globl {0}\n.type {0}, {1}function\n{0}:\n",
                                   fn.name, arm64 ? '%' : '@');
    for (const std::string& line : fn.asm_lines) {
        text += line;
        text += '\n';
    }
    text += std::format(".size {0}, .-{0}\n.text\n", fn.name);
    mod_->appendModuleInlineAsm(llvm::StringRef(text));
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
    if (sig.track_caller) {
        param_tys.push_back(ptr_ty_); // the caller's location
    }
    llvm::Type* ret_ty = to_llvm_type(sig.return_type);
    auto* fty = llvm::FunctionType::get(ret_ty, param_tys, false);
    std::string name = mangle_func_name(sig.pkg_id, *fn);
    llvm::Function* lfn = nullptr;
    if (fn->is_extern || fn->is_exported) {
        lfn = mod_->getFunction(name);
        if (lfn != nullptr && lfn->getFunctionType() != fty) {
            if (fn->is_exported) {
                diag_.report_error(fn->span, std::format("exported function '{}' does not match its other declarations", name));
            }
            lfn = nullptr;
        }
        if (lfn != nullptr && fn->is_extern) {
            llvm_funcs_.emplace(fn, lfn);
            return lfn;
        }
    }
    if (lfn == nullptr) {
        auto linkage = fn->is_extern || fn->is_exported || is_shared_runtime(sig.pkg_id, *fn) ? llvm::Function::ExternalLinkage
                                                        : llvm::Function::InternalLinkage;
        lfn = llvm::Function::Create(fty, linkage, name, *mod_);
    }
    if (!fn->library.empty()) {
        // C callers extend a narrow integer to 32 bits.
        const auto extend = [&](const Type* ty, unsigned index) {
            if (ty != nullptr && (ty->is_bool() || (ty->is_integer() && ty->bit_width() < 32))) {
                lfn->addAttributeAtIndex(index, llvm::Attribute::get(*ctx_, ty->is_signed() ? llvm::Attribute::SExt
                                                                                            : llvm::Attribute::ZExt));
            }
        };
        extend(sig.return_type, llvm::AttributeList::ReturnIndex);
        for (size_t i = 0; i < sig.params.size(); ++i) {
            extend(sig.params[i], llvm::AttributeList::FirstArgIndex + static_cast<unsigned>(i));
        }
    }
    const bool prebuilt = runtime_code_ == RuntimeCode::Separate && is_shared_runtime(sig.pkg_id, *fn);
    if (runtime_code_ == RuntimeCode::Unit && is_shared_runtime(sig.pkg_id, *fn) && !fn->is_runtime &&
        !fn->is_extern && !fn->is_intrinsic) {
        // Its code would depend on whether the program starts tasks.
        diag_.report_error(fn->span, std::format("function '{}' of std/runtime must be a 'runtime fn' or generic", fn->name));
    }
    if (fn->is_asm && !prebuilt) emit_asm_function(*fn);
    if (fn->is_exported && runtime_code_ == RuntimeCode::Whole) {
        // Lets the linker drop it from programs that do not need it.
        lfn->setSection(".text." + name);
    }
    llvm_funcs_.emplace(fn, lfn);
    if (!fn->is_extern && !fn->is_intrinsic && !prebuilt) {
        pending_funcs_.emplace_back(sig.pkg_id, fn);
    }
    if (sig.hints.cold) {
        // LLVM may still inline a small cold function, which would put its code back on the hot path.
        lfn->addFnAttr(llvm::Attribute::Cold);
        lfn->addFnAttr(llvm::Attribute::NoInline);
        lfn->addFnAttr(llvm::Attribute::OptimizeForSize);
    }
    if (sig.hints.no_split_stack) {
        lfn->addFnAttr("baf-no-split-stack");
        // Inlined, its body would get the caller's check.
        lfn->addFnAttr(llvm::Attribute::NoInline);
    }
    if (!sig.hints.target_features.empty()) {
        const std::string base = tm_->getTargetFeatureString().str();
        lfn->addFnAttr("target-features", base.empty() ? sig.hints.target_features
                                                       : base + "," + sig.hints.target_features);
    }
    if (fn->is_exported && !prebuilt && !name.starts_with("baf_")) {
        // The C library's definition wins in a program that links it.
        lfn->setLinkage(llvm::Function::WeakAnyLinkage);
    }
    if (sig.hints.no_builtins) {
        lfn->addFnAttr("no-builtins");
    }
    if (sig.hints.no_escape) {
        lfn->addFnAttr("baf-no-escape");
    }
    if (sig.hints.no_inline) {
        lfn->addFnAttr(llvm::Attribute::NoInline);
    }
    if (sig.hints.preserve_most) {
        // Calls take the convention from the callee in match_calling_conventions.
        lfn->setCallingConv(llvm::CallingConv::PreserveMost);
    }
    return lfn;
}

} // namespace baf_lang::codegen_detail
