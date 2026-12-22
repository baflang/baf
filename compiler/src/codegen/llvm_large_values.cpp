#include "codegen/llvm_codegen_internal.hpp"

#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/Instructions.h>
#include <llvm/Transforms/Utils/BasicBlockUtils.h>

namespace baf_lang::codegen_detail {

// Codegen treats arrays as values, like structs, but LLVM handles an aggregate
// value element by element: a load or store of a large array becomes as many
// instructions, and is slow to compile. This pass gives each large value a
// stack slot and moves it with memcpy instead. A function takes a large
// argument as a pointer to the caller's copy, which it only reads, and returns
// a large result through a pointer to a slot of its caller.

namespace {

// Values up to this size stay in registers, which suits small arrays.
constexpr uint64_t kLargeValueBytes = 64;

bool contains_array(llvm::Type* type) {
    if (type->isArrayTy()) {
        return true;
    }
    if (auto* st = llvm::dyn_cast<llvm::StructType>(type)) {
        for (llvm::Type* elem : st->elements()) {
            if (contains_array(elem)) return true;
        }
    }
    return false;
}

bool holds_pointer(llvm::Type* type) {
    if (type->isPointerTy()) return true;
    for (llvm::Type* part : type->subtypes()) {
        if (holds_pointer(part)) return true;
    }
    return false;
}

class LargeValues {
public:
    LargeValues(llvm::Module& mod, const char* moves_refs) : mod_(mod), layout_(mod.getDataLayout()), moves_refs_(moves_refs) {}

    bool is_large(llvm::Type* type) const {
        if (!type->isAggregateType() || !contains_array(type)) return false;
        if (auto* st = llvm::dyn_cast<llvm::StructType>(type); st != nullptr && st->isOpaque()) return false;
        return layout_.getTypeAllocSize(type).getFixedValue() > kLargeValueBytes;
    }

    // The type a function of type ft has once its large values are passed in memory.
    llvm::FunctionType* lowered_type(llvm::FunctionType* ft) const {
        llvm::Type* ret = ft->getReturnType();
        const bool sret = is_large(ret);
        bool changed = sret;
        llvm::SmallVector<llvm::Type*, 8> params;
        auto* ptr = llvm::PointerType::getUnqual(mod_.getContext());
        if (sret) params.push_back(ptr);
        for (llvm::Type* param : ft->params()) {
            if (is_large(param)) {
                params.push_back(ptr);
                changed = true;
            } else {
                params.push_back(param);
            }
        }
        if (!changed) return nullptr;
        return llvm::FunctionType::get(sret ? llvm::Type::getVoidTy(mod_.getContext()) : ret, params, ft->isVarArg());
    }

    struct Replacement {
        llvm::Function* function;
        bool sret;
    };

    // Recreates every function whose signature has a large value. Returns the old functions.
    std::vector<std::pair<llvm::Function*, Replacement>> rewrite_signatures() {
        std::vector<llvm::Function*> functions;
        for (llvm::Function& fn : mod_) functions.push_back(&fn);
        std::vector<std::pair<llvm::Function*, Replacement>> replaced;
        for (llvm::Function* old_fn : functions) {
            llvm::FunctionType* type = lowered_type(old_fn->getFunctionType());
            if (type == nullptr) continue;
            const bool sret = is_large(old_fn->getReturnType());
            auto* fn = llvm::Function::Create(type, old_fn->getLinkage(), old_fn->getAddressSpace(), "", &mod_);
            fn->copyAttributesFrom(old_fn);
            // Parameter attributes no longer match the parameters.
            fn->setAttributes(llvm::AttributeList::get(mod_.getContext(), old_fn->getAttributes().getFnAttrs(), {}, {}));
            fn->takeName(old_fn);
            fn->splice(fn->begin(), old_fn);
            fn->setSubprogram(old_fn->getSubprogram());
            old_fn->setSubprogram(nullptr);
            auto new_arg = fn->arg_begin() + (sret ? 1 : 0);
            for (llvm::Argument& arg : old_fn->args()) {
                new_arg->setName(arg.getName());
                if (is_large(arg.getType())) {
                    addresses_[&arg] = &*new_arg;
                } else {
                    arg.replaceAllUsesWith(&*new_arg);
                }
                ++new_arg;
            }
            if (sret) {
                fn->getArg(0)->setName("sret");
                sret_args_[fn] = fn->getArg(0);
            }
            replacements_[old_fn] = Replacement{fn, sret};
            replaced.emplace_back(old_fn, Replacement{fn, sret});
        }
        return replaced;
    }

    void lower_function(llvm::Function& fn, const llvm::SmallPtrSetImpl<llvm::Instruction*>& keep) {
        fn_ = &fn;
        std::vector<llvm::Instruction*> work;
        for (llvm::BasicBlock& block : fn) {
            for (llvm::Instruction& inst : block) {
                if (keep.contains(&inst)) continue;
                bool involved = is_large(inst.getType());
                for (llvm::Value* operand : inst.operands()) {
                    involved = involved || is_large(operand->getType());
                }
                if (auto* call = llvm::dyn_cast<llvm::CallInst>(&inst);
                    call != nullptr && lowered_type(call->getFunctionType()) != nullptr) {
                    involved = true;
                }
                if (involved) work.push_back(&inst);
            }
        }
        if (work.empty()) return;

        for (llvm::Instruction* inst : work) {
            // A load is copied where something needs its address, unless its store copies it directly.
            if (is_large(inst->getType()) && !llvm::isa<llvm::LoadInst>(inst)) {
                address(inst);
            }
            if (auto* store = llvm::dyn_cast<llvm::StoreInst>(inst)) {
                lower_store(store);
            } else if (auto* ret = llvm::dyn_cast<llvm::ReturnInst>(inst)) {
                lower_return(ret);
            } else if (auto* call = llvm::dyn_cast<llvm::CallInst>(inst)) {
                rewrite_call(call);
            } else if (auto* extract = llvm::dyn_cast<llvm::ExtractValueInst>(inst);
                       extract != nullptr && !is_large(extract->getType())) {
                llvm::IRBuilder<> ir(extract);
                llvm::Value* ptr = element_ptr(ir, address(extract->getAggregateOperand()),
                                               extract->getAggregateOperand()->getType(), extract->getIndices());
                llvm::Value* value = ir.CreateAlignedLoad(extract->getType(), ptr, llvm::Align(1));
                extract->replaceAllUsesWith(value);
                dead_.push_back(extract);
            } else if (!is_large(inst->getType())) {
                llvm::report_fatal_error("baf: unexpected use of a large value in " + fn.getName());
            }
        }
        for (llvm::PHINode* phi : phis_) {
            lower_phi(phi);
        }
        phis_.clear();
        for (llvm::Instruction* inst : work) {
            if (llvm::isa<llvm::LoadInst>(inst) && is_large(inst->getType()) && !addresses_.contains(inst)) {
                dead_.push_back(inst);
            }
        }

        for (llvm::Instruction* inst : dead_) {
            if (!inst->getType()->isVoidTy()) {
                inst->replaceAllUsesWith(llvm::PoisonValue::get(inst->getType()));
            }
            inst->dropAllReferences();
        }
        for (llvm::Instruction* inst : dead_) {
            inst->eraseFromParent();
        }
        dead_.clear();
    }

    void finish(const std::vector<std::pair<llvm::Function*, Replacement>>& replaced) {
        for (const auto& [old_fn, replacement] : replaced) {
            old_fn->replaceAllUsesWith(replacement.function);
            old_fn->eraseFromParent();
        }
    }

private:
    uint64_t size_of(llvm::Type* type) const { return layout_.getTypeStoreSize(type).getFixedValue(); }

    llvm::AllocaInst* slot(llvm::Type* type, const llvm::Twine& name) {
        llvm::BasicBlock& entry = fn_->getEntryBlock();
        llvm::IRBuilder<> ir(&entry, entry.getFirstInsertionPt());
        return ir.CreateAlloca(type, nullptr, name);
    }

    // Copies a value of type to dst. A copy that moves references must be seen by the write barriers.
    void copy(llvm::IRBuilder<>& ir, llvm::Value* dst, llvm::Value* src, llvm::Type* type) {
        auto* bytes = ir.getInt64(size_of(type));
        if (holds_pointer(type)) {
            auto* move = ir.CreateMemMove(dst, llvm::MaybeAlign(1), src, llvm::MaybeAlign(1), bytes);
            move->setMetadata(moves_refs_, llvm::MDNode::get(mod_.getContext(), {}));
        } else {
            ir.CreateMemMove(dst, llvm::MaybeAlign(1), src, llvm::MaybeAlign(1), bytes);
        }
    }

    // Stores value to dst without making it an SSA value.
    void store_value(llvm::IRBuilder<>& ir, llvm::Value* dst, llvm::Value* value) {
        llvm::Type* type = value->getType();
        if (llvm::isa<llvm::UndefValue>(value)) return;
        if (auto* constant = llvm::dyn_cast<llvm::Constant>(value); constant != nullptr && constant->isNullValue()) {
            auto* clear = ir.CreateMemSet(dst, ir.getInt8(0), size_of(type), llvm::MaybeAlign(1));
            // Clearing references overwrites them, which needs the write barrier.
            if (holds_pointer(type)) {
                clear->setMetadata(moves_refs_, llvm::MDNode::get(mod_.getContext(), {}));
            }
            return;
        }
        copy(ir, dst, address(value), type);
    }

    llvm::Value* element_ptr(llvm::IRBuilder<>& ir, llvm::Value* base, llvm::Type* type, llvm::ArrayRef<unsigned> indices) {
        llvm::SmallVector<llvm::Value*, 4> gep{ir.getInt32(0)};
        llvm::Type* current = type;
        for (unsigned index : indices) {
            if (auto* st = llvm::dyn_cast<llvm::StructType>(current)) {
                gep.push_back(ir.getInt32(index));
                current = st->getElementType(index);
            } else {
                gep.push_back(ir.getInt64(index));
                current = llvm::cast<llvm::ArrayType>(current)->getElementType();
            }
        }
        return ir.CreateInBoundsGEP(type, base, gep);
    }

    // The address of memory that holds the large value v and does not change while v is used.
    llvm::Value* address(llvm::Value* v) {
        if (auto it = addresses_.find(v); it != addresses_.end()) return it->second;
        llvm::Value* result = nullptr;
        if (auto* constant = llvm::dyn_cast<llvm::Constant>(v)) {
            if (llvm::isa<llvm::UndefValue>(constant)) {
                result = slot(constant->getType(), "undef");
            } else {
                auto* global = new llvm::GlobalVariable(mod_, constant->getType(), true,
                                                        llvm::GlobalValue::PrivateLinkage, constant, "large.const");
                global->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
                result = global;
            }
            addresses_[v] = result;
            return result;
        }
        auto* inst = llvm::cast<llvm::Instruction>(v);
        llvm::Type* type = inst->getType();
        if (auto* load = llvm::dyn_cast<llvm::LoadInst>(inst)) {
            auto* s = slot(type, "large.load");
            addresses_[v] = s;
            llvm::IRBuilder<> ir(load);
            copy(ir, s, load->getPointerOperand(), type);
            dead_.push_back(load);
            return s;
        }
        if (auto* insert = llvm::dyn_cast<llvm::InsertValueInst>(inst)) {
            auto* s = slot(type, "large.agg");
            addresses_[v] = s;
            llvm::IRBuilder<> ir(insert);
            store_value(ir, s, insert->getAggregateOperand());
            llvm::Value* field = element_ptr(ir, s, type, insert->getIndices());
            llvm::Value* inserted = insert->getInsertedValueOperand();
            if (is_large(inserted->getType())) {
                store_value(ir, field, inserted);
            } else {
                ir.CreateAlignedStore(inserted, field, llvm::Align(1));
            }
            dead_.push_back(insert);
            return s;
        }
        if (auto* extract = llvm::dyn_cast<llvm::ExtractValueInst>(inst)) {
            llvm::IRBuilder<> ir(extract);
            result = element_ptr(ir, address(extract->getAggregateOperand()),
                                 extract->getAggregateOperand()->getType(), extract->getIndices());
            addresses_[v] = result;
            dead_.push_back(extract);
            return result;
        }
        if (auto* select = llvm::dyn_cast<llvm::SelectInst>(inst)) {
            llvm::Value* if_true = address(select->getTrueValue());
            llvm::Value* if_false = address(select->getFalseValue());
            llvm::IRBuilder<> ir(select);
            result = ir.CreateSelect(select->getCondition(), if_true, if_false);
            addresses_[v] = result;
            dead_.push_back(select);
            return result;
        }
        if (auto* phi = llvm::dyn_cast<llvm::PHINode>(inst)) {
            auto* s = slot(type, "large.phi");
            addresses_[v] = s;
            phis_.push_back(phi);
            dead_.push_back(phi);
            return s;
        }
        if (auto* call = llvm::dyn_cast<llvm::CallInst>(inst)) {
            rewrite_call(call);
            return addresses_.at(v);
        }
        llvm::report_fatal_error("baf: cannot lower a large value in " + fn_->getName());
    }

    void lower_store(llvm::StoreInst* store) {
        llvm::Value* value = store->getValueOperand();
        if (!is_large(value->getType())) {
            llvm::report_fatal_error("baf: unexpected store of a large value");
        }
        llvm::IRBuilder<> ir(store);
        // A value loaded just to be stored is copied once, from where it was loaded.
        if (auto* load = llvm::dyn_cast<llvm::LoadInst>(value);
            load != nullptr && load->hasOneUse() && load->getParent() == store->getParent() &&
            !addresses_.contains(load) && load->isSimple() && store->isSimple()) {
            bool clobbered = false;
            for (auto* inst = load->getNextNode(); inst != store; inst = inst->getNextNode()) {
                clobbered = clobbered || inst->mayWriteToMemory();
            }
            if (!clobbered) {
                copy(ir, store->getPointerOperand(), load->getPointerOperand(), value->getType());
                addresses_[load] = load->getPointerOperand();
                dead_.push_back(load);
                dead_.push_back(store);
                return;
            }
        }
        store_value(ir, store->getPointerOperand(), value);
        dead_.push_back(store);
    }

    void lower_return(llvm::ReturnInst* ret) {
        llvm::IRBuilder<> ir(ret);
        if (llvm::Value* value = ret->getReturnValue(); value != nullptr && is_large(value->getType())) {
            store_value(ir, sret_args_.at(fn_), value);
            ir.CreateRetVoid();
            dead_.push_back(ret);
            return;
        }
        llvm::report_fatal_error("baf: unexpected return of a large value");
    }

    void rewrite_call(llvm::CallInst* call) {
        if (!rewritten_calls_.insert(call).second) return;
        llvm::FunctionType* type = lowered_type(call->getFunctionType());
        if (type == nullptr) {
            llvm::report_fatal_error("baf: unexpected call with a large value");
        }
        const bool sret = is_large(call->getType());
        llvm::SmallVector<llvm::Value*, 8> args;
        llvm::AllocaInst* result = nullptr;
        if (sret) {
            result = slot(call->getType(), "large.ret");
            addresses_[call] = result;
            args.push_back(result);
        }
        for (llvm::Value* arg : call->args()) {
            args.push_back(is_large(arg->getType()) ? address(arg) : arg);
        }
        llvm::Value* callee = call->getCalledOperand();
        if (auto* fn = llvm::dyn_cast<llvm::Function>(callee)) {
            if (auto it = replacements_.find(fn); it != replacements_.end()) {
                callee = it->second.function;
            }
        }
        llvm::IRBuilder<> ir(call);
        auto* lowered = ir.CreateCall(type, callee, args);
        lowered->setCallingConv(call->getCallingConv());
        lowered->setAttributes(llvm::AttributeList::get(mod_.getContext(), call->getAttributes().getFnAttrs(), {}, {}));
        lowered->copyMetadata(*call);
        // The callee reads this frame's slots, so the call cannot be a tail call.
        lowered->setTailCallKind(llvm::CallInst::TCK_None);
        if (!sret && !call->getType()->isVoidTy()) {
            call->replaceAllUsesWith(lowered);
        }
        dead_.push_back(call);
    }

    void lower_phi(llvm::PHINode* phi) {
        llvm::Value* dst = addresses_.at(phi);
        for (unsigned i = 0; i < phi->getNumIncomingValues(); ++i) {
            llvm::BasicBlock* pred = phi->getIncomingBlock(i);
            llvm::Value* incoming = phi->getIncomingValue(i);
            // The codegen only merges large values where control flow joins, never in a loop.
            if (auto* other = llvm::dyn_cast<llvm::PHINode>(incoming); other != nullptr && other->getParent() == phi->getParent()) {
                llvm::report_fatal_error("baf: unsupported cycle of large values in " + fn_->getName());
            }
            llvm::IRBuilder<> ir(pred->getTerminator());
            store_value(ir, dst, incoming);
        }
    }

    llvm::Module& mod_;
    const llvm::DataLayout& layout_;
    const char* moves_refs_;
    llvm::Function* fn_ = nullptr;
    llvm::DenseMap<llvm::Value*, llvm::Value*> addresses_;
    llvm::DenseMap<llvm::Function*, llvm::Value*> sret_args_;
    llvm::DenseMap<llvm::Function*, Replacement> replacements_;
    llvm::SmallPtrSet<llvm::CallInst*, 16> rewritten_calls_;
    std::vector<llvm::PHINode*> phis_;
    std::vector<llvm::Instruction*> dead_;
};

} // namespace

void CodegenImpl::lower_large_values() {
    LargeValues lowering(*mod_, kMovesReferences);
    const auto replaced = lowering.rewrite_signatures();
    // Later passes find functions through these maps.
    std::unordered_map<llvm::Function*, llvm::Function*> renamed;
    for (const auto& [old_fn, replacement] : replaced) {
        renamed.emplace(old_fn, replacement.function);
    }
    const auto rename_all = [&](auto& map) {
        for (auto& [key, fn] : map) {
            if (auto it = renamed.find(fn); it != renamed.end()) fn = it->second;
        }
    };
    rename_all(llvm_funcs_);
    rename_all(task_runner_bridges_);
    rename_all(fn_wrappers_);
    rename_all(bound_method_thunks_);
    for (const auto& [old_fn, replacement] : replaced) {
        if (auto frame = gc_frames_.extract(old_fn)) {
            frame.key() = replacement.function;
            gc_frames_.insert(std::move(frame));
        }
    }
    // The optimizer finds a frame's initialization by this store.
    llvm::SmallPtrSet<llvm::Instruction*, 16> keep;
    for (const auto& [fn, frame] : gc_frames_) {
        if (frame.init != nullptr) keep.insert(frame.init);
    }
    for (llvm::Function& fn : *mod_) {
        if (fn.isDeclaration()) continue;
        lowering.lower_function(fn, keep);
        // Large values can make a large frame, which must touch each page of the stack in turn.
        if (!fn.hasFnAttribute("probe-stack")) {
            fn.addFnAttr("probe-stack", "inline-asm");
        }
    }
    lowering.finish(replaced);
}

} // namespace baf_lang::codegen_detail
