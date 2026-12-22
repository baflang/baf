#include "codegen/llvm_codegen_internal.hpp"

#include <llvm/Analysis/ValueTracking.h>
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/IR/MDBuilder.h>
#include <llvm/Transforms/Utils/BasicBlockUtils.h>

namespace baf_lang::codegen_detail {

namespace {

bool holds_pointer(llvm::Type* type) {
    if (type->isPointerTy()) {
        return true;
    }
    for (llvm::Type* part : type->subtypes()) {
        if (holds_pointer(part)) {
            return true;
        }
    }
    return false;
}

} // namespace

// Insert the snapshot barrier before every store that can overwrite a reference
// in the heap. This runs after storage promotion, which needs to see the plain
// stores, and before LLVM's pipeline, which may merge or retype them.
//
// Roots need no barrier: the opening pause records them all. The collector
// tolerates any word in a reference slot, so the stores stay ordinary.
void CodegenImpl::insert_write_barriers() {
    auto* allocate = gc_alloc_.getCallee();
    auto* allocate_slow = gc_alloc_slow_.getCallee();

    const auto is_allocation = [&](llvm::Value* value) -> bool {
        const auto called = [&](llvm::Value* v) {
            auto* call = llvm::dyn_cast<llvm::CallInst>(v);
            return call != nullptr && (call->getCalledOperand() == allocate || call->getCalledOperand() == allocate_slow);
        };
        // The inline allocation path merges with its slow call.
        auto* phi = llvm::dyn_cast<llvm::PHINode>(value);
        return called(value) || (phi != nullptr && llvm::any_of(phi->incoming_values(), [&](llvm::Use& use) {
                                     return llvm::isa<llvm::CallInst>(use.get()) && called(use.get());
                                 }));
    };

    // A new object holds only nulls until the first call that could open a cycle.
    const auto still_new = [&](llvm::Value* object, llvm::Instruction* write) {
        auto* allocation = llvm::dyn_cast<llvm::Instruction>(object);
        if (allocation == nullptr || allocation->getParent() != write->getParent() || !is_allocation(object)) {
            return false;
        }
        for (auto* inst = allocation->getNextNode(); inst != nullptr && inst != write; inst = inst->getNextNode()) {
            if (llvm::isa<llvm::CallBase>(inst) && !llvm::isa<llvm::IntrinsicInst>(inst)) {
                return false;
            }
        }
        return true;
    };

    struct Write {
        llvm::Instruction* inst;
        llvm::Value* dst;
        llvm::Value* bytes;
    };
    std::vector<Write> writes;
    const llvm::DataLayout& layout = mod_->getDataLayout();
    for (llvm::Function& fn : *mod_) {
        for (llvm::BasicBlock& block : fn) {
            for (llvm::Instruction& inst : block) {
                llvm::Value* dst = nullptr;
                llvm::Value* bytes = nullptr;
                if (auto* store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
                    llvm::Type* type = store->getValueOperand()->getType();
                    if (!holds_pointer(type)) {
                        continue;
                    }
                    dst = store->getPointerOperand();
                    bytes = llvm::ConstantInt::get(i64_ty_, layout.getTypeStoreSize(type).getFixedValue());
                } else if (auto* move = llvm::dyn_cast<llvm::MemIntrinsic>(&inst);
                           move != nullptr && move->hasMetadata(kMovesReferences)) {
                    // A tagged memmove copies references over others, and a tagged memset clears them.
                    dst = move->getRawDest();
                    bytes = move->getLength();
                } else {
                    continue;
                }
                llvm::Value* object = llvm::getUnderlyingObject(dst, 0);
                if (llvm::isa<llvm::AllocaInst>(object) || llvm::isa<llvm::GlobalVariable>(object) ||
                    still_new(object, &inst)) {
                    continue;
                }
                if (auto* call = llvm::dyn_cast<llvm::CallInst>(object);
                    call != nullptr && call->getCalledOperand() == gc_top_slot_.getCallee()) {
                    continue;
                }
                writes.push_back({&inst, dst, bytes});
            }
        }
    }
    if (writes.empty()) {
        return;
    }

    auto* marking = llvm::cast<llvm::GlobalVariable>(mod_->getOrInsertGlobal("baf_gc_marking", i32_ty_));
    llvm::FunctionCallee barrier = mod_->getOrInsertFunction(
        "baf_gc_write_barrier", llvm::FunctionType::get(void_ty_, {ptr_ty_, i64_ty_}, false));
    auto* barrier_fn = llvm::cast<llvm::Function>(barrier.getCallee());
    // Keep the rare call from spilling registers on the usual path.
    barrier_fn->setCallingConv(llvm::CallingConv::PreserveMost);
    barrier_fn->addFnAttr(llvm::Attribute::Cold);
    barrier_fn->addFnAttr(llvm::Attribute::NoUnwind);
    barrier_fn->addFnAttr(llvm::Attribute::WillReturn);
    // It reads program memory but writes only collector state.
    barrier_fn->setMemoryEffects(llvm::MemoryEffects::readOnly() |
                                 llvm::MemoryEffects::inaccessibleMemOnly());

    llvm::MDNode* unlikely = llvm::MDBuilder(*ctx_).createUnlikelyBranchWeights();
    for (const Write& write : writes) {
        llvm::IRBuilder<> ir(write.inst);
        // Atomic, so that no pass moves the load across a safepoint.
        auto* state = ir.CreateAlignedLoad(i32_ty_, marking, llvm::Align(4), "gc.marking");
        state->setAtomic(llvm::AtomicOrdering::Monotonic);
        llvm::Value* active = ir.CreateICmpNE(state, llvm::ConstantInt::get(i32_ty_, 0));
        llvm::Instruction* then = llvm::SplitBlockAndInsertIfThen(active, write.inst->getIterator(), false, unlikely);
        auto* call = llvm::IRBuilder<>(then).CreateCall(barrier, {write.dst, write.bytes});
        call->setCallingConv(llvm::CallingConv::PreserveMost);
    }
}

} // namespace baf_lang::codegen_detail
