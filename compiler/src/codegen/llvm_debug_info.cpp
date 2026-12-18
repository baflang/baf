// DWARF debug info.
//
// Each package is one compile unit. Its name is the import path of its first
// file ("net/http/server.baf") and its compilation directory is the package's
// real directory. Files are named by their base name in that directory, so
// debuggers find the sources, and the runtime's stack traces map a directory
// back to the import path through the compile units (runtime/src/trace.cpp).
//
// Debug builds describe functions, types and local variables. Optimized
// builds describe only functions (with inlined calls) and lines, which is
// what stack traces need.

#include "codegen/llvm_codegen_internal.hpp"

#include <llvm/BinaryFormat/Dwarf.h>
#include <llvm/IR/DebugInfoMetadata.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/Instructions.h>

#include <filesystem>
#include <format>

namespace baf_lang::codegen_detail {

namespace {

// DWARF 4 keeps the runtime's reader simple: plain string and address forms.
constexpr unsigned kDwarfVersion = 4;

std::string absolute_dir(std::string_view file) {
    std::error_code ec;
    std::filesystem::path path = std::filesystem::absolute(std::filesystem::path(file), ec);
    if (ec) path = std::filesystem::path(file);
    return path.lexically_normal().parent_path().string();
}

} // namespace

void CodegenImpl::init_debug_info() {
    mod_->addModuleFlag(llvm::Module::Warning, "Dwarf Version", kDwarfVersion);
    mod_->addModuleFlag(llvm::Module::Warning, "Debug Info Version", llvm::DEBUG_METADATA_VERSION);
}

llvm::DIFile* CodegenImpl::debug_file(std::string_view file) {
    llvm::DIFile*& di = debug_files_[std::string(file)];
    if (di == nullptr) {
        di = llvm::DIFile::get(*ctx_, std::filesystem::path(file).filename().string(), absolute_dir(file));
    }
    return di;
}

CodegenImpl::DebugUnit& CodegenImpl::debug_unit(std::string_view file) {
    // Keyed by directory, which is the package, also for instances of generic functions.
    DebugUnit& unit = debug_units_[absolute_dir(file)];
    if (unit.builder == nullptr) {
        std::string shown(file);
        if (auto it = sema_.source_paths.find(shown); it != sema_.source_paths.end()) {
            shown = it->second;
        }
        unit.builder = std::make_unique<llvm::DIBuilder>(*mod_);
        llvm::DIFile* cu_file = llvm::DIFile::get(*ctx_, shown, absolute_dir(file));
        const bool optimized = profile_ == BuildProfile::Optimized;
        unit.unit = unit.builder->createCompileUnit(
            llvm::DISourceLanguageName(llvm::dwarf::DW_LANG_C99), cu_file, "baf", optimized, "", 0, "",
            // Not LineTablesOnly even in optimized builds: that mode describes only functions
            // with inlined calls, leaving the rest to the symbol table, whose names are mangled.
            llvm::DICompileUnit::FullDebug,
            0, true, false, llvm::DICompileUnit::DebugNameTableKind::None);
    }
    return unit;
}

llvm::DIType* CodegenImpl::debug_type(const Type* ty) {
    if (ty == nullptr || ty->is_void() || ty->is_nil()) return nullptr;
    if (auto it = debug_types_.find(ty); it != debug_types_.end()) return it->second;
    llvm::DIBuilder& dib = *debug_units_.begin()->second.builder;
    const llvm::DataLayout& layout = mod_->getDataLayout();
    const auto basic = [&](unsigned encoding) {
        return dib.createBasicType(ty->name, ty->bit_width(), encoding);
    };
    const auto pointer_to = [&](llvm::DIType* pointee, llvm::StringRef name = "") {
        return dib.createPointerType(pointee, 64, 0, std::nullopt, name);
    };
    // A struct whose fields are given in order with their LLVM layout.
    const auto record = [&](llvm::StringRef name, llvm::Type* lty,
                            std::initializer_list<std::pair<llvm::StringRef, llvm::DIType*>> fields) {
        const llvm::StructLayout* sl = layout.getStructLayout(llvm::cast<llvm::StructType>(lty));
        std::vector<llvm::Metadata*> members;
        unsigned i = 0;
        for (const auto& [field_name, field_ty] : fields) {
            llvm::Type* elem = llvm::cast<llvm::StructType>(lty)->getElementType(i);
            members.push_back(dib.createMemberType(nullptr, field_name, nullptr, 0,
                                                   layout.getTypeSizeInBits(elem), 0,
                                                   sl->getElementOffsetInBits(i), llvm::DINode::FlagZero,
                                                   field_ty));
            ++i;
        }
        return dib.createStructType(nullptr, name, nullptr, 0, layout.getTypeSizeInBits(lty), 0,
                                    llvm::DINode::FlagZero, nullptr, dib.getOrCreateArray(members));
    };
    llvm::DIType* result = nullptr;
    switch (ty->kind) {
    case TypeKind::Bool: result = basic(llvm::dwarf::DW_ATE_boolean); break;
    case TypeKind::I8:
    case TypeKind::I16:
    case TypeKind::I32:
    case TypeKind::I64: result = basic(llvm::dwarf::DW_ATE_signed); break;
    case TypeKind::U8: result = basic(llvm::dwarf::DW_ATE_unsigned_char); break;
    case TypeKind::U16:
    case TypeKind::U32:
    case TypeKind::U64: result = basic(llvm::dwarf::DW_ATE_unsigned); break;
    case TypeKind::F32:
    case TypeKind::F64: result = basic(llvm::dwarf::DW_ATE_float); break;
    case TypeKind::String: {
        llvm::DIType* byte = dib.createBasicType("u8", 8, llvm::dwarf::DW_ATE_unsigned_char);
        llvm::DIType* len = dib.createBasicType("i64", 64, llvm::dwarf::DW_ATE_signed);
        result = record("str", baf_string_ty_, {{"data", pointer_to(byte)}, {"len", len}});
        break;
    }
    // Recursive types go through a struct, which is cached before its fields.
    case TypeKind::Pointer: result = pointer_to(debug_type(ty->elem), ty->name); break;
    case TypeKind::Slice: {
        llvm::DIType* elem = debug_type(ty->elem);
        llvm::DIType* len = dib.createBasicType("i64", 64, llvm::dwarf::DW_ATE_signed);
        result = record(ty->name, baf_slice_ty_, {{"data", pointer_to(elem)}, {"len", len}, {"cap", len}});
        break;
    }
    case TypeKind::Array: {
        llvm::DIType* elem = debug_type(ty->elem);
        llvm::Metadata* range = dib.getOrCreateSubrange(0, static_cast<int64_t>(ty->array_len));
        result = dib.createArrayType(layout.getTypeSizeInBits(to_llvm_type(ty)), 0, elem,
                                     dib.getOrCreateArray({range}));
        break;
    }
    case TypeKind::Map: {
        auto* opaque = dib.createStructType(nullptr, ty->name, nullptr, 0, uint64_t{0}, 0,
                                            llvm::DINode::FlagFwdDecl, nullptr, nullptr);
        result = pointer_to(opaque, ty->name);
        break;
    }
    case TypeKind::Struct: {
        auto* st = llvm::cast<llvm::StructType>(to_llvm_type(ty));
        llvm::DICompositeType* composite = dib.createStructType(
            nullptr, ty->name, nullptr, 0, layout.getTypeSizeInBits(st), 0, llvm::DINode::FlagZero, nullptr,
            nullptr);
        debug_types_[ty] = composite;
        const llvm::StructLayout* sl = layout.getStructLayout(st);
        std::vector<llvm::Metadata*> members;
        for (const StructFieldInfo& field : ty->struct_info->fields) {
            const auto index = static_cast<unsigned>(field.index);
            if (index >= st->getNumElements()) continue;
            members.push_back(dib.createMemberType(
                composite, field.name, nullptr, 0, layout.getTypeSizeInBits(st->getElementType(index)), 0,
                sl->getElementOffsetInBits(index), llvm::DINode::FlagZero, debug_type(field.type)));
        }
        dib.replaceArrays(composite, dib.getOrCreateArray(members));
        debug_types_[ty] = composite;
        return composite;
    }
    case TypeKind::Interface:
    case TypeKind::Any: {
        llvm::DIType* opaque = pointer_to(nullptr);
        result = record(ty->name, baf_iface_ty_, {{"type", opaque}, {"data", opaque}});
        break;
    }
    case TypeKind::Func: {
        llvm::DIType* opaque = pointer_to(nullptr);
        result = record(ty->name, baf_closure_ty_, {{"fn", opaque}, {"env", opaque}});
        break;
    }
    case TypeKind::Tuple: {
        auto* st = llvm::cast<llvm::StructType>(to_llvm_type(ty));
        const llvm::StructLayout* sl = layout.getStructLayout(st);
        std::vector<llvm::Metadata*> members;
        for (unsigned i = 0; i < ty->tuple_elems.size(); ++i) {
            members.push_back(dib.createMemberType(
                nullptr, std::format("_{}", i), nullptr, 0, layout.getTypeSizeInBits(st->getElementType(i)), 0,
                sl->getElementOffsetInBits(i), llvm::DINode::FlagZero, debug_type(ty->tuple_elems[i])));
        }
        result = dib.createStructType(nullptr, ty->name, nullptr, 0, layout.getTypeSizeInBits(st), 0,
                                      llvm::DINode::FlagZero, nullptr, dib.getOrCreateArray(members));
        break;
    }
    default: break;
    }
    debug_types_[ty] = result;
    return result;
}

void CodegenImpl::begin_debug_function(FuncCtx& fctx, llvm::Function* fn, std::string_view file,
                                       const std::string& name, SourceLoc at, const FuncSig* sig) {
    if (file.empty()) return;
    DebugUnit& unit = debug_unit(file);
    llvm::DIBuilder& dib = *unit.builder;
    llvm::DIFile* di_file = debug_file(file);
    std::vector<llvm::Metadata*> types;
    if (full_debug_info() && sig != nullptr) {
        types.push_back(debug_type(sig->return_type));
        if (sig->receiver_type != nullptr) types.push_back(debug_type(sig->receiver_type));
        for (const Type* p : sig->params) types.push_back(debug_type(p));
    }
    llvm::DISubroutineType* fn_type = dib.createSubroutineType(dib.getOrCreateTypeArray(types));
    auto sp_flags = llvm::DISubprogram::SPFlagDefinition;
    if (profile_ == BuildProfile::Optimized) sp_flags |= llvm::DISubprogram::SPFlagOptimized;
    if (fn->hasLocalLinkage()) sp_flags |= llvm::DISubprogram::SPFlagLocalToUnit;
    // No linkage name: debuggers then show and break on the source name, as in "Point.move".
    llvm::DISubprogram* sp = dib.createFunction(unit.unit, name, "", di_file, at.line, fn_type,
                                                at.line, llvm::DINode::FlagPrototyped, sp_flags);
    fn->setSubprogram(sp);
    fctx.di_scope = sp;
    fctx.di_file = di_file;
    fctx.di_builder = &dib;
    // The prologue (frame setup, parameter stores) has no line, so a breakpoint
    // on the function stops after it, with the parameters in place.
    builder_.SetCurrentDebugLocation({});
}

void CodegenImpl::set_debug_location(const FuncCtx& fctx, SourceSpan span) {
    if (fctx.di_scope == nullptr) return;
    builder_.SetCurrentDebugLocation(
        llvm::DILocation::get(*ctx_, span.start.line, span.start.col, fctx.di_scope));
}

llvm::DIScope* CodegenImpl::begin_debug_block(FuncCtx& fctx, SourceSpan span) {
    llvm::DIScope* saved = fctx.di_scope;
    if (saved != nullptr && full_debug_info()) {
        fctx.di_scope = fctx.di_builder->createLexicalBlock(saved, fctx.di_file, span.start.line, span.start.col);
    }
    return saved;
}

void CodegenImpl::declare_debug_variable(FuncCtx& fctx, const std::string& name, const VarStorage& vs,
                                         SourceSpan span, unsigned arg_no) {
    if (!full_debug_info() || fctx.di_scope == nullptr || name.empty() || name == "_") return;
    llvm::DIType* type = debug_type(vs.type);
    if (type == nullptr) return;
    // Find the stack slot: a variable's own alloca, a slot of the GC frame, or
    // a frame slot that holds the address of its heap box.
    int64_t offset = 0;
    llvm::Value* base = vs.ptr;
    llvm::APInt bytes(64, 0);
    base = base->stripAndAccumulateConstantOffsets(mod_->getDataLayout(), bytes, true);
    offset = bytes.getSExtValue();
    auto* alloca = llvm::dyn_cast<llvm::AllocaInst>(base);
    if (alloca == nullptr) return;
    llvm::SmallVector<uint64_t, 4> ops;
    if (offset != 0) {
        ops.push_back(llvm::dwarf::DW_OP_plus_uconst);
        ops.push_back(static_cast<uint64_t>(offset));
    }
    if (vs.is_escaped_box) ops.push_back(llvm::dwarf::DW_OP_deref);

    llvm::DIBuilder& dib = *fctx.di_builder;
    llvm::DILocalVariable* var =
        arg_no > 0 ? dib.createParameterVariable(fctx.di_scope, name, arg_no, fctx.di_file, span.start.line, type,
                                                 true)
                   : dib.createAutoVariable(fctx.di_scope, name, fctx.di_file, span.start.line, type, true);
    auto* loc = llvm::DILocation::get(*ctx_, span.start.line, span.start.col, fctx.di_scope);
    dib.insertDeclare(alloca, var, dib.createExpression(ops), loc, builder_.GetInsertPoint());
}

void CodegenImpl::declare_debug_capture(FuncCtx& fctx, const std::string& name, const Type* ty, unsigned index,
                                        SourceSpan span) {
    if (!full_debug_info() || fctx.di_scope == nullptr || fctx.env_slot == nullptr) return;
    llvm::DIType* type = debug_type(ty);
    if (type == nullptr) return;
    llvm::APInt bytes(64, 0);
    llvm::Value* base = fctx.env_slot->stripAndAccumulateConstantOffsets(mod_->getDataLayout(), bytes, true);
    auto* alloca = llvm::dyn_cast<llvm::AllocaInst>(base);
    if (alloca == nullptr) return;
    // frame slot -> environment -> the captured variable's box -> its value
    llvm::SmallVector<uint64_t, 6> ops{llvm::dwarf::DW_OP_plus_uconst, bytes.getZExtValue(), llvm::dwarf::DW_OP_deref};
    if (index > 0) {
        ops.push_back(llvm::dwarf::DW_OP_plus_uconst);
        ops.push_back(uint64_t{index} * 8);
    }
    ops.push_back(llvm::dwarf::DW_OP_deref);
    llvm::DIBuilder& dib = *fctx.di_builder;
    llvm::DILocalVariable* var = dib.createAutoVariable(fctx.di_scope, name, fctx.di_file, span.start.line, type, true);
    auto* loc = llvm::DILocation::get(*ctx_, span.start.line, span.start.col, fctx.di_scope);
    dib.insertDeclare(alloca, var, dib.createExpression(ops), loc, builder_.GetInsertPoint());
}

void CodegenImpl::finish_debug_info() {
    if (debug_units_.empty()) return;
    for (auto& [pkg, unit] : debug_units_) {
        unit.builder->finalize();
    }
    // Later passes add instructions without locations, and code emitted for
    // one function can borrow another's location. Calls in a function with
    // debug info need a location in that function (the verifier insists, for
    // inlining), so give them the nearest one before them.
    for (llvm::Function& fn : *mod_) {
        if (fn.isDeclaration()) continue;
        llvm::DISubprogram* sp = fn.getSubprogram();
        if (sp == nullptr) {
            // main and the tests would lose their names in traces inlined into the entry point.
            const bool entry = fn.getName() == "__baf_entry";
            for (llvm::Instruction& inst : llvm::instructions(fn)) {
                inst.setDebugLoc({});
                if (auto* call = llvm::dyn_cast<llvm::CallInst>(&inst); entry && call != nullptr) {
                    if (llvm::Function* callee = call->getCalledFunction();
                        callee != nullptr && callee->getSubprogram() != nullptr) {
                        call->setIsNoInline();
                    }
                }
            }
            continue;
        }
        auto* fallback = llvm::DILocation::get(*ctx_, 0, 0, sp);
        for (llvm::BasicBlock& block : fn) {
            const llvm::DILocation* last = nullptr;
            for (llvm::Instruction& inst : block) {
                const llvm::DILocation* loc = inst.getDebugLoc().get();
                if (loc != nullptr && loc->getInlinedAt() == nullptr && loc->getScope()->getSubprogram() != sp) {
                    inst.setDebugLoc({});
                    loc = nullptr;
                }
                if (loc != nullptr) {
                    last = loc;
                } else if (llvm::isa<llvm::CallBase>(inst)) {
                    inst.setDebugLoc(last != nullptr ? llvm::DebugLoc(last) : llvm::DebugLoc(fallback));
                }
            }
        }
    }
}

} // namespace baf_lang::codegen_detail
