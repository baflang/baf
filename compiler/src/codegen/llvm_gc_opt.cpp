#include "codegen/llvm_codegen_internal.hpp"

#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/IR/CFG.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/Transforms/Utils/BasicBlockUtils.h>
#include <llvm/Transforms/Utils/Local.h>

namespace baf_lang::codegen_detail {

namespace {

using InstructionSet = llvm::SmallPtrSet<llvm::Instruction*, 32>;
using SlotSet = llvm::SmallPtrSet<llvm::Value*, 32>;
using RootSlots = llvm::ArrayRef<llvm::GetElementPtrInst*>;
using FunctionSet = llvm::SmallPtrSet<llvm::Function*, 32>;

bool is_null(llvm::Value* value) {
    return llvm::isa<llvm::ConstantPointerNull>(value);
}

bool is_write_only_root_slot(llvm::Value* addr, const SlotSet& slots) {
    if (!slots.contains(addr)) {
        return false;
    }
    for (llvm::User* user : addr->users()) {
        auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
        if (!store || !store->isSimple() || store->getPointerOperand() != addr) {
            return false;
        }
    }
    return true;
}

// A spill is compiler-owned memory whose address is never exposed. The
// non-null definition must dominate all loads of the spilled reference.
bool find_spill_loads(llvm::StoreInst* definition, const SlotSet& slots,
                      llvm::SmallVectorImpl<llvm::LoadInst*>& loads) {
    llvm::Value* addr = definition->getPointerOperand();
    auto* alloca = llvm::dyn_cast<llvm::AllocaInst>(addr);
    if (!slots.contains(addr) && !alloca) {
        return false;
    }
    for (llvm::User* user : addr->users()) {
        if (auto* load = llvm::dyn_cast<llvm::LoadInst>(user); load && load->isSimple()) {
            loads.push_back(load);
        } else if (auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
                   !store || !store->isSimple() || store->getPointerOperand() != addr ||
                   (store != definition && !is_null(store->getValueOperand()))) {
            return false;
        }
    }
    return true;
}

// A carrier is compiler-owned memory, such as a local slice, whose address is
// never exposed but which any store may write. Its loads, including loads of
// fields, may return the stored reference or something else.
bool find_carrier_loads(llvm::Value* addr, const SlotSet& slots,
                        llvm::SmallVectorImpl<llvm::LoadInst*>& loads) {
    if (!slots.contains(addr) && !llvm::isa<llvm::AllocaInst>(addr)) {
        return false;
    }
    llvm::SmallVector<llvm::Value*, 8> pending{addr};
    while (!pending.empty()) {
        llvm::Value* field = pending.pop_back_val();
        for (llvm::User* user : field->users()) {
            if (auto* load = llvm::dyn_cast<llvm::LoadInst>(user); load && load->isSimple()) {
                loads.push_back(load);
            } else if (auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
                       store && store->isSimple() && store->getPointerOperand() == field &&
                       store->getValueOperand() != field) {
                continue;
            } else if (auto* gep = llvm::dyn_cast<llvm::GetElementPtrInst>(user);
                       gep && gep->getPointerOperand() == field && gep->hasAllConstantIndices()) {
                pending.push_back(gep);
            } else {
                return false;
            }
        }
    }
    return true;
}

// Reports whether inst atomically accesses an integer, which neither captures
// the address nor moves a reference.
bool is_integer_atomic(const llvm::Instruction* inst) {
    if (!inst->isAtomic() || inst->isVolatile()) {
        return false;
    }
    if (auto* load = llvm::dyn_cast<llvm::LoadInst>(inst)) {
        return load->getType()->isIntegerTy();
    }
    if (auto* store = llvm::dyn_cast<llvm::StoreInst>(inst)) {
        return store->getValueOperand()->getType()->isIntegerTy();
    }
    if (auto* swap = llvm::dyn_cast<llvm::AtomicCmpXchgInst>(inst)) {
        return swap->getNewValOperand()->getType()->isIntegerTy();
    }
    auto* rmw = llvm::dyn_cast<llvm::AtomicRMWInst>(inst);
    return rmw != nullptr && rmw->getType()->isIntegerTy();
}

class ReferenceUses {
public:
    ReferenceUses(const SlotSet& slots, const FunctionSet& borrowing)
        : slots_(slots), borrowing_(borrowing) {}

    bool stack_candidate(llvm::CallInst* allocation, SlotSet& spills) {
        return walk({allocation}, {}, nullptr, &spills, allocation->getParent(),
                    !in_cycle(allocation->getParent()));
    }

    bool local_root(llvm::Value* address, RootSlots roots, InstructionSet& uses) {
        if (address != roots.front()) {
            return walk({address}, roots, &uses, nullptr, nullptr);
        }
        llvm::SmallVector<llvm::Value*, 8> loads;
        for (llvm::User* user : address->users()) {
            if (auto* load = llvm::dyn_cast<llvm::LoadInst>(user); load && load->isSimple()) {
                uses.insert(load);
                loads.push_back(load);
            } else if (auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
                       store && store->isSimple() && store->getPointerOperand() == address) {
                uses.insert(store);
            } else {
                return false;
            }
        }
        return walk(loads, {}, &uses, nullptr, nullptr);
    }

private:
    // Follow a borrowed argument into its callee. A visited argument closes a
    // recursive cycle, but the proof still checks all uses in that cycle.
    //
    // A promoted allocation gets one stack slot per call. When it runs at most
    // once per call (acyclic), a local alias cannot outlive the object it
    // names, so aliases may flow through phis and reassigned memory. Inside a
    // loop they could carry one iteration's object into the next, which the
    // stack slot would then overwrite. Borrowed aliases live in callee frames,
    // which end before the caller's allocation can run again.
    bool walk(llvm::ArrayRef<llvm::Value*> values, RootSlots mirrored_roots,
              InstructionSet* local_uses, SlotSet* spills, llvm::BasicBlock* allocation_block,
              bool acyclic = false) {
        const bool follow_loaded_refs = local_uses != nullptr;
        struct Work {
            llvm::Value* value;
            bool local;
        };
        llvm::SmallVector<Work, 16> pending;
        llvm::SmallPtrSet<llvm::Value*, 32> local_seen, borrowed_seen;
        for (llvm::Value* value : values) {
            pending.push_back({value, true});
        }
        while (!pending.empty()) {
            auto [value, local] = pending.pop_back_val();
            auto& seen = local ? local_seen : borrowed_seen;
            if (!seen.insert(value).second) {
                continue;
            }
            for (llvm::Use& operand : value->uses()) {
                auto* user = llvm::dyn_cast<llvm::Instruction>(operand.getUser());
                if (!user) {
                    return false;
                }
                if (local && local_uses) {
                    local_uses->insert(user);
                }
                if (is_integer_atomic(user)) {
                    continue;
                }
                if (auto* load = llvm::dyn_cast<llvm::LoadInst>(user)) {
                    if (!load->isSimple()) {
                        return false;
                    }
                    if (follow_loaded_refs && (load->getType()->isPointerTy() ||
                                               load->getType()->isAggregateType())) {
                        pending.push_back({load, local});
                    }
                } else if (auto* store = llvm::dyn_cast<llvm::StoreInst>(user)) {
                    if (!store->isSimple()) {
                        return false;
                    }
                    if (&operand == &store->getOperandUse(0)) {
                        if (local && llvm::is_contained(mirrored_roots, store->getPointerOperand())) {
                            continue;
                        }
                        llvm::SmallVector<llvm::LoadInst*, 8> loads;
                        const bool carries = spills && (!local || acyclic);
                        if (find_spill_loads(store, slots_, loads) &&
                            (!local || !allocation_block || store->getParent() == allocation_block) &&
                            llvm::all_of(loads, [&](llvm::LoadInst* load) { return dominates(store, load); })) {
                            for (auto* load : loads) {
                                pending.push_back({load, local});
                            }
                            if (local && spills && slots_.contains(store->getPointerOperand())) {
                                spills->insert(store->getPointerOperand());
                            }
                        } else if (is_write_only_root_slot(store->getPointerOperand(), slots_)) {
                            continue;
                        } else if (carries &&
                                   (loads.clear(), find_carrier_loads(carrier_base(store->getPointerOperand()),
                                                                      slots_, loads))) {
                            // The memory may also hold other references, so it stays a root.
                            for (auto* load : loads) {
                                pending.push_back({load, local});
                            }
                        } else {
                            return false;
                        }
                    }
                } else if (llvm::isa<llvm::GetElementPtrInst, llvm::BitCastInst>(user)) {
                    pending.push_back({user, local});
                } else if (llvm::isa<llvm::SelectInst, llvm::ExtractValueInst, llvm::InsertValueInst>(user) ||
                           (llvm::isa<llvm::PHINode>(user) &&
                            (follow_loaded_refs || !local || (spills && acyclic)))) {
                    // Slices and strings carry the reference inside an aggregate.
                    if (user->getType()->isPointerTy() || user->getType()->isAggregateType()) {
                        pending.push_back({user, local});
                    }
                } else if (auto* call = llvm::dyn_cast<llvm::CallBase>(user)) {
                    auto* callee = call->getCalledFunction();
                    if (!callee || !call->isArgOperand(&operand)) {
                        return false;
                    }
                    if (borrowing_.contains(callee)) {
                        continue;
                    }
                    // memset, memcpy and memmove read or write the bytes
                    // behind the reference but keep no copy of it. Root
                    // tracking must still see a copy of an object's
                    // contents, since it may carry the object's references.
                    // A volatile memset used to erase a secret still only
                    // writes to the object and cannot make it escape.
                    if (auto* mem = llvm::dyn_cast<llvm::MemIntrinsic>(call);
                        mem && (!mem->isVolatile() || llvm::isa<llvm::MemSetInst>(mem)) && !follow_loaded_refs) {
                        continue;
                    }
                    unsigned index = call->getArgOperandNo(&operand);
                    if (callee->isDeclaration() || index >= callee->arg_size()) {
                        return false;
                    }
                    pending.push_back({callee->getArg(index), false});
                } else if (!llvm::isa<llvm::ICmpInst>(user)) {
                    // Returning an alias, storing it somewhere opaque, or
                    // exposing its address as an integer can extend its life.
                    return false;
                }
            }
        }
        return true;
    }

    // Returns the memory that addr is a constant offset into.
    static llvm::Value* carrier_base(llvm::Value* addr) {
        while (auto* gep = llvm::dyn_cast<llvm::GetElementPtrInst>(addr)) {
            if (!gep->hasAllConstantIndices()) {
                break;
            }
            addr = gep->getPointerOperand();
        }
        return addr;
    }

    // Reports whether block can run more than once in a call of its function.
    static bool in_cycle(llvm::BasicBlock* block) {
        llvm::SmallPtrSet<llvm::BasicBlock*, 32> seen;
        llvm::SmallVector<llvm::BasicBlock*, 16> pending(llvm::successors(block));
        while (!pending.empty()) {
            llvm::BasicBlock* next = pending.pop_back_val();
            if (next == block) {
                return true;
            }
            if (seen.insert(next).second) {
                llvm::append_range(pending, llvm::successors(next));
            }
        }
        return false;
    }

    bool dominates(llvm::Instruction* def, llvm::Instruction* use) {
        if (def->getParent() == use->getParent()) {
            return def->comesBefore(use);
        }
        auto& tree = dom_trees_[def->getFunction()];
        if (!tree) {
            tree = std::make_unique<llvm::DominatorTree>(*def->getFunction());
        }
        return tree->dominates(def, use);
    }

    const SlotSet& slots_;
    const FunctionSet& borrowing_;
    std::unordered_map<llvm::Function*, std::unique_ptr<llvm::DominatorTree>> dom_trees_;
};

using BlockSet = llvm::SmallPtrSet<llvm::BasicBlock*, 32>;

void mark_predecessors(BlockSet& blocks, llvm::SmallVectorImpl<llvm::BasicBlock*>& pending) {
    while (!pending.empty()) {
        auto* block = pending.pop_back_val();
        for (auto* pred : llvm::predecessors(block)) {
            if (blocks.insert(pred).second) {
                pending.push_back(pred);
            }
        }
    }
}

void clear_dead_roots(RootSlots roots, const InstructionSet& uses,
                     const std::unordered_map<llvm::BasicBlock*, llvm::Instruction*>& last_call,
                     const BlockSet& can_collect) {
    std::unordered_map<llvm::BasicBlock*, llvm::Instruction*> last_use;
    BlockSet live;
    llvm::SmallVector<llvm::BasicBlock*, 16> pending;
    for (auto* use : uses) {
        auto* block = use->getParent();
        if (live.insert(block).second) {
            pending.push_back(block);
            last_use.emplace(block, use);
        } else if (last_use.at(block)->comesBefore(use)) {
            last_use.at(block) = use;
        }
    }
    // Ignoring kills is conservative at reassignments and loop backedges.
    // It also lets this pass avoid inserting repeated clears in dead regions.
    mark_predecessors(live, pending);

    auto clear_at = [&](llvm::Instruction* ip) {
        llvm::IRBuilder<> ir(ip);
        for (auto* slot : roots) {
            ir.CreateStore(llvm::ConstantPointerNull::get(llvm::cast<llvm::PointerType>(slot->getType())), slot);
        }
    };
    BlockSet cleared;
    for (auto& block : *roots.front()->getFunction()) {
        if (!live.contains(&block)) {
            continue;
        }
        bool live_successor = false;
        bool collecting_successor = false;
        for (auto* succ : llvm::successors(&block)) {
            collecting_successor |= can_collect.contains(succ);
            live_successor |= live.contains(succ);
        }
        if (live_successor) {
            for (auto* succ : llvm::successors(&block)) {
                if (!live.contains(succ) && can_collect.contains(succ) && cleared.insert(succ).second) {
                    clear_at(&*succ->getFirstInsertionPt());
                }
            }
            continue;
        }
        auto use_it = last_use.find(&block);
        if (use_it == last_use.end()) {
            continue;
        }
        auto* last = use_it->second;
        auto* store = llvm::dyn_cast<llvm::StoreInst>(last);
        if (roots.size() == 1 && store && store->getPointerOperand() == roots.front() &&
            is_null(store->getValueOperand())) {
            continue;
        }
        auto call_it = last_call.find(&block);
        if (!collecting_successor && (call_it == last_call.end() || !last->comesBefore(call_it->second))) {
            continue;
        }
        if (llvm::isa<llvm::PHINode>(last)) {
            clear_at(&*block.getFirstInsertionPt());
        } else if (!last->isTerminator()) {
            clear_at(last->getNextNode());
        }
    }
}

// The slot is only storage if every use follows a local definition in one
// block and no collection can occur anywhere in that block.
bool can_omit_root(llvm::GetElementPtrInst* slot, const InstructionSet& uses,
                   const std::unordered_map<llvm::BasicBlock*, llvm::Instruction*>& last_call) {
    llvm::Instruction* first = nullptr;
    for (auto* use : uses) {
        if (first && first->getParent() != use->getParent()) {
            return false;
        }
        if (!first || use->comesBefore(first)) {
            first = use;
        }
    }
    auto* store = llvm::dyn_cast_or_null<llvm::StoreInst>(first);
    return store && store->getPointerOperand() == slot && !last_call.contains(first->getParent());
}

} // namespace

void CodegenImpl::sink_gc_frame_push(
    llvm::Function* fn, GcFrame& frame,
    const std::unordered_map<llvm::BasicBlock*, llvm::Instruction*>& last_call,
    const BlockSet& can_collect) {
    if (!frame.push || !frame.prev || !frame.count || !frame.init || !frame.root_objects.empty()) {
        return;
    }
    llvm::BasicBlock* entry = &fn->getEntryBlock();
    if (frame.push->getParent() != entry || last_call.contains(entry)) {
        return;
    }

    llvm::SmallPtrSet<llvm::BasicBlock*, 8> prefix;
    llvm::BasicBlock* push_bb = entry;
    while (!last_call.contains(push_bb)) {
        prefix.insert(push_bb);
        llvm::BasicBlock* next_collect = nullptr;
        int collect_succs = 0;
        for (auto* succ : llvm::successors(push_bb)) {
            if (can_collect.contains(succ)) {
                next_collect = succ;
                ++collect_succs;
            }
        }
        if (collect_succs != 1 || next_collect->getSinglePredecessor() != push_bb ||
            prefix.contains(next_collect)) {
            break;
        }
        push_bb = next_collect;
    }
    if (push_bb == entry) {
        return;
    }

    llvm::DominatorTree dom(*fn);
    for (auto* b : can_collect) {
        if (!prefix.contains(b) && !dom.dominates(push_bb, b)) {
            return;
        }
    }

    BlockSet reachable_from_push;
    {
        llvm::SmallVector<llvm::BasicBlock*, 16> work{push_bb};
        reachable_from_push.insert(push_bb);
        while (!work.empty()) {
            auto* b = work.pop_back_val();
            for (auto* succ : llvm::successors(b)) {
                if (reachable_from_push.insert(succ).second) {
                    work.push_back(succ);
                }
            }
        }
    }
    for (auto* b : prefix) {
        if (reachable_from_push.contains(b)) {
            return;
        }
    }
    for (auto* pop : frame.pops) {
        if (reachable_from_push.contains(pop->getParent()) && !dom.dominates(push_bb, pop->getParent())) {
            return;
        }
    }

    auto* top_call = llvm::dyn_cast<llvm::CallInst>(frame.push->getPointerOperand());
    auto* old_top = llvm::dyn_cast<llvm::LoadInst>(frame.prev->getValueOperand());
    auto* prev_ptr = llvm::dyn_cast<llvm::GetElementPtrInst>(frame.prev->getPointerOperand());
    auto* cnt_ptr = llvm::dyn_cast<llvm::GetElementPtrInst>(frame.count->getPointerOperand());
    auto* roots_ptr = llvm::dyn_cast<llvm::GetElementPtrInst>(frame.init->getPointerOperand());
    if (!old_top || !prev_ptr || !cnt_ptr || !roots_ptr) {
        return;
    }
    if (top_call && top_call->getParent() == entry) {
        for (llvm::User* user : top_call->users()) {
            auto* inst = llvm::dyn_cast<llvm::Instruction>(user);
            if (!inst) {
                return;
            }
            if (inst == old_top || inst == frame.push) {
                continue;
            }
            auto* store = llvm::dyn_cast<llvm::StoreInst>(inst);
            if (!store || !llvm::is_contained(frame.pops, store)) {
                return;
            }
        }
    }

    llvm::SmallVector<llvm::GetElementPtrInst*, 16> mirrored_slots;
    for (auto* slot : frame.slots) {
        bool need_mirror = false;
        for (llvm::User* user : slot->users()) {
            auto* inst = llvm::dyn_cast<llvm::Instruction>(user);
            if (!inst) {
                return;
            }
            if (!dom.dominates(push_bb, inst->getParent())) {
                if (reachable_from_push.contains(inst->getParent())) {
                    return;
                }
                if (auto* load = llvm::dyn_cast<llvm::LoadInst>(inst); load && load->isSimple()) {
                    need_mirror = true;
                } else if (auto* store = llvm::dyn_cast<llvm::StoreInst>(inst);
                           store && store->isSimple() && store->getPointerOperand() == slot) {
                    need_mirror = true;
                } else {
                    return;
                }
            }
        }
        if (need_mirror) {
            mirrored_slots.push_back(slot);
        }
    }

    // Remove pops on non-collecting fast paths that never pushed the frame.
    std::vector<llvm::StoreInst*> kept_pops;
    kept_pops.reserve(frame.pops.size());
    for (auto* pop : frame.pops) {
        if (!reachable_from_push.contains(pop->getParent())) {
            auto* prev_val = llvm::dyn_cast<llvm::Instruction>(pop->getValueOperand());
            pop->eraseFromParent();
            if (prev_val) {
                llvm::RecursivelyDeleteTriviallyDeadInstructions(prev_val);
            }
        } else {
            kept_pops.push_back(pop);
        }
    }
    frame.pops = std::move(kept_pops);

    auto ip = push_bb->getFirstInsertionPt();
    prev_ptr->moveBefore(ip);
    cnt_ptr->moveBefore(ip);
    roots_ptr->moveBefore(ip);
    for (auto* slot : frame.slots) {
        slot->moveBefore(ip);
    }
    if (top_call && top_call->getParent() == entry) {
        top_call->moveBefore(ip);
    }
    old_top->moveBefore(ip);
    frame.prev->moveBefore(ip);
    frame.count->moveBefore(ip);
    frame.init->moveBefore(ip);

    for (auto* slot : mirrored_slots) {
        llvm::IRBuilder<> entry_ir(frame.storage->getNextNode());
        auto* mirror = entry_ir.CreateAlloca(ptr_ty_, nullptr, "gc.mirror");
        entry_ir.CreateStore(llvm::ConstantPointerNull::get(llvm::cast<llvm::PointerType>(ptr_ty_)), mirror);
        llvm::SmallVector<llvm::Instruction*, 8> non_dom_uses;
        for (llvm::User* user : slot->users()) {
            auto* inst = llvm::cast<llvm::Instruction>(user);
            if (!dom.dominates(push_bb, inst->getParent())) {
                non_dom_uses.push_back(inst);
            }
        }
        for (auto* inst : non_dom_uses) {
            inst->replaceUsesOfWith(slot, mirror);
        }
        llvm::IRBuilder<> push_ir(push_bb, ip);
        auto* val = push_ir.CreateLoad(ptr_ty_, mirror, "gc.mirror.val");
        push_ir.CreateStore(val, slot);
    }

    frame.push->moveBefore(ip);
}

void CodegenImpl::optimize_gc_storage() {
    SlotSet slots;
    for (const auto& [fn, frame] : gc_frames_) {
        slots.insert(frame.slots.begin(), frame.slots.end());
    }

    struct Promotion {
        StackCandidate candidate;
        SlotSet spills;
    };
    std::vector<Promotion> promotions;
    std::vector<StackCandidate> heap_allocations;
    std::unordered_map<llvm::Function*, uint64_t> stack_bytes;
    const llvm::DataLayout& layout = mod_->getDataLayout();
    FunctionSet borrowing;
    // These runtime functions consume their arguments within the call and
    // neither return nor retain a reference to them.
    for (auto callee : {rt_printf_, rt_memcmp_, rt_str_switch_short_, rt_str_switch_long_}) {
        borrowing.insert(llvm::cast<llvm::Function>(callee.getCallee()));
    }
    for (llvm::Function& f : *mod_) {
        const llvm::StringRef name = f.getName();
        if (name == "baf_task_sem_release" || name == "baf_task_futex_wake" || name == "baf_task_can_spin" ||
            name == "baf_crypto_has_sha256" || name == "baf_crypto_sha256_blocks" || name == "baf_crypto_sha256_pbkdf2") {
            borrowing.insert(&f);
        }
    }
    ReferenceUses escape(slots, borrowing);
    for (auto candidate : stack_candidates_) {
        uint64_t size = layout.getTypeAllocSize(candidate.type);
        uint64_t& used = stack_bytes[candidate.allocation->getFunction()];
        SlotSet spills;
        if (used + size <= 8192 &&
            (!candidate.has_refs || gc_frames_.contains(candidate.allocation->getFunction())) &&
            escape.stack_candidate(candidate.allocation, spills)) {
            used += size;
            promotions.push_back({candidate, std::move(spills)});
        } else {
            heap_allocations.push_back(candidate);
            std::string_view reason = "stack lifetime could not be proven";
            if (used + size > 8192) {
                reason = "function stack allocation budget exceeded";
            } else if (candidate.has_refs && !gc_frames_.contains(candidate.allocation->getFunction())) {
                reason = "GC frame unavailable for stack promotion";
            }
            report_heap_escape(candidate.file, candidate.span, candidate.description, reason);
        }
    }

    auto move_slot_to_stack = [&](llvm::Value* slot, FuncCtx& fctx) {
        auto* storage = create_entry_alloca(fctx, ptr_ty_, "local.ptr");
        llvm::IRBuilder<> ir(storage->getNextNode());
        ir.CreateStore(llvm::ConstantPointerNull::get(ptr_ty_), storage);
        slot->replaceAllUsesWith(storage);
    };
    for (const auto& [candidate, spills] : promotions) {
        auto* allocation = candidate.allocation;
        FuncCtx fctx;
        fctx.fn = allocation->getFunction();
        auto* storage = create_entry_alloca(fctx, candidate.type, "local.object");
        if (candidate.has_refs) {
            // Frame compaction moves this object into the shadow frame.
            gc_frames_.at(fctx.fn).root_objects.push_back(storage);
        }
        llvm::IRBuilder<> ir(allocation);
        ir.CreateStore(llvm::Constant::getNullValue(candidate.type), storage);
        allocation->replaceAllUsesWith(storage);
        allocation->eraseFromParent();
        for (auto* slot : spills) {
            move_slot_to_stack(slot, fctx);
        }
    }
    for (auto candidate : heap_allocations) {
        auto* allocation = candidate.allocation;
        auto* block = allocation->getParent();
        auto* continuation = block->splitBasicBlock(allocation->getIterator(), "alloc.cont");
        block->getTerminator()->eraseFromParent();
        builder_.SetInsertPoint(block);
        FuncCtx fctx;
        fctx.fn = block->getParent();
        llvm::Value* ptr = emit_gc_alloc_size(fctx, layout.getTypeAllocSize(candidate.type),
                                             llvm::cast<llvm::Constant>(allocation->getArgOperand(0)),
                                             allocation->getName().str());
        builder_.CreateBr(continuation);
        allocation->replaceAllUsesWith(ptr);
        allocation->eraseFromParent();
        llvm::MergeBlockIntoPredecessor(continuation);
    }

    FunctionSet non_collecting = borrowing;
    if (sema_.uses_spawn) {
        non_collecting.erase(llvm::cast<llvm::Function>(rt_printf_.getCallee()));
    }
    for (const auto& [decl, fn] : llvm_funcs_) {
        if (decl->is_extern ? decl->is_runtime : !decl->is_intrinsic && !may_gc_funcs_.contains(decl)) {
            non_collecting.insert(fn);
        }
    }
    for (auto callee : {bounds_panic_, slice_bounds_panic_,
                        nil_iface_panic_, nil_ptr_panic_, div_zero_panic_, neg_shift_panic_,
                        rt_panic_str_, rt_panic_arg_, gc_top_slot_}) {
        non_collecting.insert(llvm::cast<llvm::Function>(callee.getCallee()));
    }

    ReferenceUses liveness(slots, borrowing);
    for (auto& [fn, frame] : gc_frames_) {
        std::unordered_map<llvm::BasicBlock*, llvm::Instruction*> last_call;
        BlockSet can_collect;
        llvm::SmallVector<llvm::BasicBlock*, 16> pending;
        for (auto& block : *fn) {
            for (auto& inst : block) {
                if (auto* call = llvm::dyn_cast<llvm::CallBase>(&inst);
                    call && !llvm::isa<llvm::IntrinsicInst>(call) &&
                    !non_collecting.contains(call->getCalledFunction())) {
                    last_call[&block] = call;
                }
            }
            if (last_call.contains(&block)) {
                can_collect.insert(&block);
                pending.push_back(&block);
            }
        }
        mark_predecessors(can_collect, pending);
        FuncCtx fctx;
        fctx.fn = fn;
        for (auto local : frame.locals) {
            auto roots = RootSlots(frame.slots).slice(local.first_slot, local.count);
            auto* slot = roots.front();
            InstructionSet uses;
            if (!slot->use_empty() && liveness.local_root(local.address, roots, uses)) {
                if (local.address == slot && can_omit_root(slot, uses, last_call)) {
                    move_slot_to_stack(slot, fctx);
                } else {
                    clear_dead_roots(roots, uses, last_call, can_collect);
                }
            }
        }
        sink_gc_frame_push(fn, frame, last_call, can_collect);
    }

    // Compact the shadow frame after eliminating slots. The collector can
    // skip the frame altogether when its last slot has become ordinary storage.
    for (auto& [fn, frame] : gc_frames_) {
        llvm::SmallVector<llvm::GetElementPtrInst*, 16> retained;
        for (auto* slot : frame.slots) {
            if (slot->use_empty()) {
                slot->eraseFromParent();
            } else {
                retained.push_back(slot);
            }
        }
        const llvm::DataLayout& dl = mod_->getDataLayout();
        uint64_t object_words = 0;
        for (auto* object : frame.root_objects) {
            object_words += (dl.getTypeAllocSize(object->getAllocatedType()) + 7) / 8;
        }
        if (retained.size() == frame.slots.size() && frame.root_objects.empty()) {
            continue;
        }
        if (retained.empty() && frame.root_objects.empty()) {
            for (auto* pop : frame.pops) {
                auto* prev = llvm::cast<llvm::Instruction>(pop->getValueOperand());
                pop->eraseFromParent();
                llvm::RecursivelyDeleteTriviallyDeadInstructions(prev);
            }
            frame.push->eraseFromParent();
            for (auto* store : {frame.count, frame.init, frame.prev}) {
                auto* addr = llvm::cast<llvm::Instruction>(store->getPointerOperand());
                auto* value = llvm::dyn_cast<llvm::Instruction>(store->getValueOperand());
                store->eraseFromParent();
                if (value) {
                    llvm::RecursivelyDeleteTriviallyDeadInstructions(value);
                }
                llvm::RecursivelyDeleteTriviallyDeadInstructions(addr);
            }
            continue;
        }

        auto* roots_type = llvm::ArrayType::get(ptr_ty_, retained.size() + object_words);
        auto* frame_type = llvm::StructType::get(*ctx_, {ptr_ty_, i64_ty_, roots_type});
        llvm::IRBuilder<> ir(frame.storage);
        auto* storage = ir.CreateAlloca(frame_type, nullptr, "gc.compact");
        frame.storage->replaceAllUsesWith(storage);
        frame.storage->eraseFromParent();
        auto* roots = llvm::cast<llvm::GetElementPtrInst>(frame.init->getPointerOperand());
        llvm::cast<llvm::GetElementPtrInst>(frame.prev->getPointerOperand())->setSourceElementType(frame_type);
        llvm::cast<llvm::GetElementPtrInst>(frame.count->getPointerOperand())->setSourceElementType(frame_type);
        roots->setSourceElementType(frame_type);
        roots->setResultElementType(roots_type);
        frame.init->setOperand(0, llvm::Constant::getNullValue(roots_type));
        frame.count->setOperand(0, llvm::ConstantInt::get(i64_ty_, retained.size() + object_words));
        for (auto [index, slot] : llvm::enumerate(retained)) {
            slot->setSourceElementType(roots_type);
            slot->setOperand(2, llvm::ConstantInt::get(i64_ty_, index));
        }
        // Objects follow the slots. The frame's initial null store zeroes them
        // before the frame is pushed, and the collector scans every word.
        // Non-reference words are ignored unless they match a heap object.
        uint64_t next_word = retained.size();
        llvm::IRBuilder<> obj_ir(storage->getNextNode());
        for (auto* object : frame.root_objects) {
            llvm::Value* addr = obj_ir.CreateStructGEP(frame_type, storage, 2, "gc.object.base");
            addr = obj_ir.CreateConstInBoundsGEP2_64(roots_type, addr, 0, next_word, "gc.object");
            const uint64_t words = (dl.getTypeAllocSize(object->getAllocatedType()) + 7) / 8;
            object->replaceAllUsesWith(addr);
            object->eraseFromParent();
            next_word += words;
        }
    }
}

} // namespace baf_lang::codegen_detail
