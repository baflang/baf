#include "codegen/llvm_codegen_internal.hpp"

namespace baf_lang::codegen_detail {

void CodegenImpl::collect_ptr_offsets(const Type* ty, uint64_t base_offset, std::vector<uint64_t>& out) {
    if (ty == nullptr) return;
    if (ty->is_pointer() || ty->is_map() || ty->is_slice() || ty->is_string()) {
        // BafSlice and BafString have data pointer at offset 0; Pointer & Map are ptr at offset 0.
        out.push_back(base_offset);
        return;
    }
    if (ty->is_func()) {
        const llvm::StructLayout* cl = mod_->getDataLayout().getStructLayout(baf_closure_ty_);
        out.push_back(base_offset + cl->getElementOffset(1));
        return;
    }
    if (ty->is_interface() || ty->is_any()) {
        const llvm::StructLayout* il = mod_->getDataLayout().getStructLayout(baf_iface_ty_);
        out.push_back(base_offset + il->getElementOffset(1));
        return;
    }
    if (ty->is_array()) {
        if (count_gc_ptrs_in_type(ty->elem) == 0) return;
        const uint64_t stride = mod_->getDataLayout().getTypeAllocSize(to_llvm_type(ty->elem));
        for (uint64_t i = 0; i < ty->array_len; ++i) {
            collect_ptr_offsets(ty->elem, base_offset + i * stride, out);
        }
        return;
    }
    if (ty->is_tuple()) {
        auto* st_llvm = llvm::cast<llvm::StructType>(to_llvm_type(ty));
        const llvm::StructLayout* layout = mod_->getDataLayout().getStructLayout(st_llvm);
        for (size_t i = 0; i < ty->tuple_elems.size(); ++i) {
            uint64_t elem_off = base_offset + layout->getElementOffset(static_cast<unsigned>(i));
            collect_ptr_offsets(ty->tuple_elems[i], elem_off, out);
        }
        return;
    }
    if (ty->is_struct()) {
        llvm::StructType* st_llvm = struct_llvm_types_.at(ty);
        const llvm::StructLayout* layout = mod_->getDataLayout().getStructLayout(st_llvm);
        const StructInfo* info = ty->struct_info;
        for (size_t i = 0; i < info->fields.size(); ++i) {
            uint64_t field_off = base_offset + layout->getElementOffset(static_cast<unsigned>(i));
            collect_ptr_offsets(info->fields[i].type, field_off, out);
        }
    }
}

size_t CodegenImpl::count_gc_ptrs_in_type(const Type* ty) {
    if (ty == nullptr) return 0;
    if (ty->is_pointer() || ty->is_map() || ty->is_slice() || ty->is_string() ||
        ty->is_func() || ty->is_interface() || ty->is_any()) return 1;
    if (ty->is_array()) {
        return ty->array_len * count_gc_ptrs_in_type(ty->elem);
    }
    if (ty->is_tuple()) {
        size_t n = 0;
        for (const Type* el : ty->tuple_elems) {
            n += count_gc_ptrs_in_type(el);
        }
        return n;
    }
    if (ty->is_struct()) {
        size_t n = 0;
        for (const auto& f : ty->struct_info->fields) {
            n += count_gc_ptrs_in_type(f.type);
        }
        return n;
    }
    return 0;
}

llvm::Constant* CodegenImpl::create_type_desc_from_offsets(std::string_view label, uint64_t size,
                                                           const std::vector<uint64_t>& offsets) {
    llvm::Constant* name_str = create_global_string(label, std::string("__baf_tname_") + std::string(label));
    llvm::Constant* offsets_ptr = llvm::ConstantPointerNull::get(ptr_ty_);
    if (!offsets.empty()) {
        std::vector<llvm::Constant*> elems;
        elems.reserve(offsets.size());
        for (uint64_t off : offsets) {
            elems.push_back(llvm::ConstantInt::get(i64_ty_, off));
        }
        auto* arr_ty = llvm::ArrayType::get(i64_ty_, offsets.size());
        auto* arr_init = llvm::ConstantArray::get(arr_ty, elems);
        auto* offsets_gv = new llvm::GlobalVariable(
            *mod_, arr_ty, true, llvm::GlobalValue::PrivateLinkage,
            arr_init, std::string("__baf_toffsets_") + std::string(label));
        offsets_gv->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
        offsets_ptr = offsets_gv;
    }
    auto* desc_init = llvm::ConstantStruct::get(
        baf_type_desc_ty_,
        {
            name_str,
            llvm::ConstantInt::get(i64_ty_, size),
            llvm::ConstantInt::get(i64_ty_, offsets.size()),
            offsets_ptr,
            llvm::ConstantPointerNull::get(ptr_ty_),
            llvm::ConstantPointerNull::get(ptr_ty_),
        });
    auto* desc_gv = new llvm::GlobalVariable(
        *mod_, baf_type_desc_ty_, true, llvm::GlobalValue::PrivateLinkage,
        desc_init, std::string("__baf_tdesc_") + std::string(label));
    desc_gv->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
    return desc_gv;
}

llvm::Constant* CodegenImpl::get_defer_node_desc() {
    if (defer_node_desc_ != nullptr) {
        return defer_node_desc_;
    }
    const llvm::StructLayout* layout = mod_->getDataLayout().getStructLayout(baf_defer_node_ty_);
    std::vector<uint64_t> offsets{
        layout->getElementOffset(0), // next
        layout->getElementOffset(2), // env
    };
    uint64_t sz = mod_->getDataLayout().getTypeAllocSize(baf_defer_node_ty_);
    defer_node_desc_ = create_type_desc_from_offsets("BafDeferNode", sz, offsets);
    return defer_node_desc_;
}

static bool is_type_box_comparable(const Type* ty) {
    if (ty == nullptr) return false;
    switch (ty->kind) {
    case TypeKind::Bool:
    case TypeKind::I8:
    case TypeKind::I16:
    case TypeKind::I32:
    case TypeKind::I64:
    case TypeKind::U8:
    case TypeKind::U16:
    case TypeKind::U32:
    case TypeKind::U64:
    case TypeKind::F32:
    case TypeKind::F64:
    case TypeKind::String:
    case TypeKind::Pointer:
    case TypeKind::Interface:
    case TypeKind::Any:
        return true;
    case TypeKind::Struct:
        if (ty->is_payload_enum()) return ty->is_comparable();
        if (!ty->struct_info) return false;
        for (const auto& f : ty->struct_info->fields) {
            if (!is_type_box_comparable(f.type)) return false;
        }
        return true;
    case TypeKind::Tuple:
        for (const Type* el : ty->tuple_elems) {
            if (!is_type_box_comparable(el)) return false;
        }
        return true;
    case TypeKind::Array:
        return is_type_box_comparable(ty->elem);
    case TypeKind::Void:
    case TypeKind::Nil:
    case TypeKind::Slice:
    case TypeKind::Map:
    case TypeKind::Func:
        return false;
    }
    return false;
}

llvm::Constant* CodegenImpl::get_or_create_eq_fn(const Type* ty) {
    if (ty == nullptr) {
        return llvm::ConstantPointerNull::get(ptr_ty_);
    }
    if (ty->is_pointer()) {
        return llvm::cast<llvm::Constant>(rt_ptr_eq_.getCallee());
    }
    if (!is_type_box_comparable(ty)) {
        return llvm::ConstantPointerNull::get(ptr_ty_);
    }
    if (auto it = type_eq_fns_.find(ty); it != type_eq_fns_.end()) {
        return it->second;
    }

    auto* eq_fty = llvm::FunctionType::get(bool_ty_, {ptr_ty_, ptr_ty_}, false);
    auto* eq_fn = llvm::Function::Create(
        eq_fty, llvm::Function::InternalLinkage,
        std::format("__baf_eq_{}", eq_fn_counter_++), *mod_);
    type_eq_fns_.emplace(ty, eq_fn);

    {
        llvm::IRBuilderBase::InsertPointGuard guard(builder_);
        auto* bb = llvm::BasicBlock::Create(*ctx_, "entry", eq_fn);
        builder_.SetInsertPoint(bb);
        auto ait = eq_fn->arg_begin();
        llvm::Value* lhs_ptr = &*ait++;
        llvm::Value* rhs_ptr = &*ait;
        lhs_ptr->setName("lhs");
        rhs_ptr->setName("rhs");

        llvm::Type* llvm_ty = to_llvm_type(ty);
        if (llvm_ty->isEmptyTy()) {
            builder_.CreateRet(llvm::ConstantInt::getTrue(bool_ty_));
        } else {
            llvm::Value* lhs_val = builder_.CreateLoad(llvm_ty, lhs_ptr, "lhs.val");
            llvm::Value* rhs_val = builder_.CreateLoad(llvm_ty, rhs_ptr, "rhs.val");
            builder_.CreateRet(emit_value_eq(ty, lhs_val, rhs_val, eq_fn));
        }
    }
    return eq_fn;
}

llvm::Constant* CodegenImpl::get_or_create_type_desc(const Type* ty) {
    if (auto it = type_descs_.find(ty); it != type_descs_.end()) {
        return it->second;
    }
    llvm::Type* llvm_ty = to_llvm_type(ty);
    uint64_t size = mod_->getDataLayout().getTypeAllocSize(llvm_ty);

    std::vector<uint64_t> offsets;
    collect_ptr_offsets(ty, 0, offsets);

    llvm::Constant* name_str = create_global_string(ty->name, "__baf_tname_" + ty->name);
    llvm::Constant* offsets_ptr = llvm::ConstantPointerNull::get(ptr_ty_);
    if (!offsets.empty()) {
        std::vector<llvm::Constant*> elems;
        elems.reserve(offsets.size());
        for (uint64_t off : offsets) {
            elems.push_back(llvm::ConstantInt::get(i64_ty_, off));
        }
        auto* arr_ty = llvm::ArrayType::get(i64_ty_, offsets.size());
        auto* arr_init = llvm::ConstantArray::get(arr_ty, elems);
        auto* offsets_gv = new llvm::GlobalVariable(
            *mod_, arr_ty, true, llvm::GlobalValue::PrivateLinkage,
            arr_init, "__baf_toffsets_" + ty->name);
        offsets_gv->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
        offsets_ptr = offsets_gv;
    }

    llvm::Constant* eq_fn = get_or_create_eq_fn(ty);
    auto* desc_init = llvm::ConstantStruct::get(
        baf_type_desc_ty_,
        {
            name_str,
            llvm::ConstantInt::get(i64_ty_, size),
            llvm::ConstantInt::get(i64_ty_, offsets.size()),
            offsets_ptr,
            eq_fn,
            llvm::ConstantPointerNull::get(ptr_ty_),
        });
    auto* desc_gv = new llvm::GlobalVariable(
        *mod_, baf_type_desc_ty_, true, llvm::GlobalValue::PrivateLinkage,
        desc_init, "__baf_tdesc_" + ty->name);
    desc_gv->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
    type_descs_.emplace(ty, desc_gv);
    return desc_gv;
}

} // namespace baf_lang::codegen_detail
