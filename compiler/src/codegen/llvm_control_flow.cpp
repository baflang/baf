#include "codegen/llvm_codegen_internal.hpp"

#include <cstring>
#include <unordered_set>

namespace baf_lang::codegen_detail {

namespace {

std::optional<uint64_t> try_get_const_int(const SemaResult& sema, const Expr* e, const Type* ty) {
    if (!e || !ty || !ty->is_integer()) {
        return std::nullopt;
    }
    if (auto cit = sema.comptime_expr_values.find(e); cit != sema.comptime_expr_values.end()) {
        const ConstVal& cv = cit->second;
        if (cv.type && cv.type->is_integer()) {
            return cv.type->is_signed() ? static_cast<uint64_t>(cv.i64_val) : cv.u64_val;
        }
    }
    if (const auto* il = std::get_if<IntLitExpr>(&e->node)) {
        return il->value;
    }
    if (const auto* un = std::get_if<UnaryExpr>(&e->node)) {
        if (un->op == TokenKind::Minus || un->op == TokenKind::Plus) {
            if (auto inner = try_get_const_int(sema, un->operand.get(), ty)) {
                return (un->op == TokenKind::Minus) ? (0ULL - *inner) : *inner;
            }
        }
    }
    return std::nullopt;
}

std::optional<std::string_view> try_get_const_str(const SemaResult& sema, const Expr* e) {
    if (!e) {
        return std::nullopt;
    }
    if (auto cit = sema.comptime_expr_values.find(e); cit != sema.comptime_expr_values.end()) {
        if (cit->second.type && cit->second.type->is_string()) {
            return cit->second.str_val;
        }
    }
    if (const auto* sl = std::get_if<StringLitExpr>(&e->node)) {
        return sl->value;
    }
    return std::nullopt;
}

uint64_t pack_short_str_key(std::string_view s) {
    const size_t len = s.size();
    const char* p = s.data();
    if (len >= 4) {
        uint32_t lo = 0;
        uint32_t hi = 0;
        std::memcpy(&lo, p, 4);
        std::memcpy(&hi, p + len - 4, 4);
        return (static_cast<uint64_t>(hi) << 32) | static_cast<uint64_t>(lo);
    }
    if (len >= 2) {
        uint16_t lo = 0;
        std::memcpy(&lo, p, 2);
        const uint8_t hi = static_cast<uint8_t>(p[len - 1]);
        return (static_cast<uint64_t>(hi) << 16) | static_cast<uint64_t>(lo);
    }
    if (len == 1) {
        return static_cast<uint8_t>(p[0]);
    }
    return 0;
}

uint64_t hash_short_str_key(uint64_t key_bits, uint64_t len) {
    const uint64_t h = (key_bits ^ (len * 0x9e3779b97f4a7c15ULL)) * 0xbf58476d1ce4e5b9ULL;
    return h ^ (h >> 32);
}

uint64_t hash_long_str_key(std::string_view s) {
    const uint64_t len = s.size();
    const char* p = s.data();
    uint64_t a = 0;
    uint64_t b = 0;
    if (len >= 8) {
        std::memcpy(&a, p, 8);
        std::memcpy(&b, p + len - 8, 8);
        if (len > 16) {
            uint64_t mid = 0;
            std::memcpy(&mid, p + (len >> 1) - 4, 8);
            b ^= mid * 0xbf58476d1ce4e5b9ULL;
        }
    } else if (len >= 4) {
        uint32_t lo = 0;
        uint32_t hi = 0;
        std::memcpy(&lo, p, 4);
        std::memcpy(&hi, p + len - 4, 4);
        a = lo;
        b = hi;
    } else if (len >= 2) {
        uint16_t lo = 0;
        std::memcpy(&lo, p, 2);
        a = lo;
        b = static_cast<uint8_t>(p[len - 1]);
    } else if (len == 1) {
        a = static_cast<uint8_t>(p[0]);
    }
    uint64_t h = (a ^ (len * 0x9e3779b97f4a7c15ULL)) * 0xbf58476d1ce4e5b9ULL;
    h ^= b * 0x9e3779b97f4a7c15ULL;
    return h ^ (h >> 32);
}

} // namespace

llvm::Value* CodegenImpl::emit_value_eq(const Type* ty, llvm::Value* lhs, llvm::Value* rhs, llvm::Function* fn) {
    if (ty->is_float()) {
        return builder_.CreateFCmpOEQ(lhs, rhs);
    }
    if (ty->is_string()) {
        llvm::Value* ldata = builder_.CreateExtractValue(lhs, 0);
        llvm::Value* llen = builder_.CreateExtractValue(lhs, 1);
        llvm::Value* rdata = builder_.CreateExtractValue(rhs, 0);
        llvm::Value* rlen = builder_.CreateExtractValue(rhs, 1);
        llvm::Value* len_eq = builder_.CreateICmpEQ(llen, rlen);
        auto* cmp_bb = llvm::BasicBlock::Create(*ctx_, "str.cmp", fn);
        auto* end_bb = llvm::BasicBlock::Create(*ctx_, "str.cmp.end", fn);
        llvm::BasicBlock* entry_bb = builder_.GetInsertBlock();
        builder_.CreateCondBr(len_eq, cmp_bb, end_bb);

        builder_.SetInsertPoint(cmp_bb);
        llvm::Value* mc = builder_.CreateCall(rt_memcmp_, {ldata, rdata, llen});
        llvm::Value* bytes_eq = builder_.CreateICmpEQ(mc, llvm::ConstantInt::get(i32_ty_, 0));
        builder_.CreateBr(end_bb);

        builder_.SetInsertPoint(end_bb);
        auto* phi = builder_.CreatePHI(bool_ty_, 2);
        phi->addIncoming(llvm::ConstantInt::get(bool_ty_, 0), entry_bb);
        phi->addIncoming(bytes_eq, cmp_bb);
        return phi;
    }
    if (ty->is_slice()) {
        llvm::Value* ldata = builder_.CreateExtractValue(lhs, 0);
        llvm::Value* rdata = builder_.CreateExtractValue(rhs, 0);
        return builder_.CreateICmpEQ(ldata, rdata);
    }
    if (ty->is_func()) {
        llvm::Value* lfn = builder_.CreateExtractValue(lhs, 0);
        llvm::Value* rfn = builder_.CreateExtractValue(rhs, 0);
        return builder_.CreateICmpEQ(lfn, rfn);
    }
    if (ty->is_interface() || ty->is_any()) {
        llvm::Value* litab = builder_.CreateExtractValue(lhs, 0);
        llvm::Value* ldata = builder_.CreateExtractValue(lhs, 1);
        llvm::Value* ritab = builder_.CreateExtractValue(rhs, 0);
        llvm::Value* rdata = builder_.CreateExtractValue(rhs, 1);
        return builder_.CreateCall(
            rt_iface_eq_,
            {litab, ldata, ritab, rdata, llvm::ConstantInt::get(bool_ty_, ty->is_any() ? 1 : 0)});
    }
    if (ty->is_payload_enum()) {
        const EnumInfo& info = *ty->enum_info;
        llvm::Value* ltag = builder_.CreateExtractValue(lhs, 0, "enum.ltag");
        llvm::Value* rtag = builder_.CreateExtractValue(rhs, 0, "enum.rtag");
        llvm::Value* tags_eq = builder_.CreateICmpEQ(ltag, rtag, "enum.tageq");
        auto* match_bb = llvm::BasicBlock::Create(*ctx_, "enum.eq.match", fn);
        auto* end_bb = llvm::BasicBlock::Create(*ctx_, "enum.eq.end", fn);
        llvm::BasicBlock* entry_bb = builder_.GetInsertBlock();
        builder_.CreateCondBr(tags_eq, match_bb, end_bb);

        builder_.SetInsertPoint(match_bb);
        auto* def_bb = llvm::BasicBlock::Create(*ctx_, "enum.eq.def", fn);
        auto* sw = builder_.CreateSwitch(ltag, def_bb, static_cast<unsigned>(info.variants.size()));
        auto* tag_int_ty = llvm::cast<llvm::IntegerType>(ltag->getType());
        std::vector<std::pair<llvm::BasicBlock*, llvm::Value*>> incoming;
        incoming.emplace_back(entry_bb, llvm::ConstantInt::getFalse(bool_ty_));

        builder_.SetInsertPoint(def_bb);
        builder_.CreateBr(end_bb);
        incoming.emplace_back(def_bb, llvm::ConstantInt::getFalse(bool_ty_));

        for (size_t i = 0; i < info.variants.size(); ++i) {
            const EnumVariantInfo& v = info.variants[i];
            auto* cbb = llvm::BasicBlock::Create(*ctx_, "enum.eq.case", fn);
            sw->addCase(llvm::ConstantInt::get(tag_int_ty, v.u64_val), cbb);
            builder_.SetInsertPoint(cbb);
            if (v.payload == nullptr) {
                builder_.CreateBr(end_bb);
                incoming.emplace_back(cbb, llvm::ConstantInt::getTrue(bool_ty_));
            } else {
                llvm::Value* lp = emit_enum_payload_fn(lhs, ty, i, fn);
                llvm::Value* rp = emit_enum_payload_fn(rhs, ty, i, fn);
                llvm::Value* eq = emit_value_eq(v.payload, lp, rp, fn);
                llvm::BasicBlock* done_bb = builder_.GetInsertBlock();
                builder_.CreateBr(end_bb);
                incoming.emplace_back(done_bb, eq);
            }
        }

        builder_.SetInsertPoint(end_bb);
        auto* phi = builder_.CreatePHI(bool_ty_, static_cast<unsigned>(incoming.size()), "enum.eq");
        for (const auto& [bb, val] : incoming) {
            phi->addIncoming(val, bb);
        }
        return phi;
    }
    if (ty->is_array()) {
        if (ty->array_len == 0) {
            return llvm::ConstantInt::getTrue(bool_ty_);
        }
        auto is_plain_int_bytes = [](auto& self, const Type* t) -> bool {
            if (t == nullptr) return false;
            if (t->is_plain_integer()) return true;
            return t->is_array() && self(self, t->elem);
        };
        llvm::Type* arr_ty = to_llvm_type(ty);
        llvm::AllocaInst* lhs_buf = create_fn_entry_alloca(fn, arr_ty, "arr.eq.lbuf");
        llvm::AllocaInst* rhs_buf = create_fn_entry_alloca(fn, arr_ty, "arr.eq.rbuf");
        builder_.CreateStore(lhs, lhs_buf);
        builder_.CreateStore(rhs, rhs_buf);
        if (is_plain_int_bytes(is_plain_int_bytes, ty->elem)) {
            uint64_t bytes = mod_->getDataLayout().getTypeAllocSize(arr_ty);
            llvm::Value* mc = builder_.CreateCall(rt_memcmp_, {lhs_buf, rhs_buf, llvm::ConstantInt::get(i64_ty_, bytes)});
            return builder_.CreateICmpEQ(mc, llvm::ConstantInt::get(i32_ty_, 0));
        }
        llvm::BasicBlock* pre_bb = builder_.GetInsertBlock();
        auto* cond_bb = llvm::BasicBlock::Create(*ctx_, "arr.eq.cond", fn);
        auto* body_bb = llvm::BasicBlock::Create(*ctx_, "arr.eq.body", fn);
        auto* inc_bb = llvm::BasicBlock::Create(*ctx_, "arr.eq.inc", fn);
        auto* eq_true_bb = llvm::BasicBlock::Create(*ctx_, "arr.eq.true", fn);
        auto* end_bb = llvm::BasicBlock::Create(*ctx_, "arr.eq.end", fn);
        builder_.CreateBr(cond_bb);

        builder_.SetInsertPoint(cond_bb);
        auto* idx = builder_.CreatePHI(i64_ty_, 2, "arr.eq.i");
        idx->addIncoming(llvm::ConstantInt::get(i64_ty_, 0), pre_bb);
        builder_.CreateCondBr(
            builder_.CreateICmpULT(idx, llvm::ConstantInt::get(i64_ty_, ty->array_len)), body_bb, eq_true_bb);

        builder_.SetInsertPoint(body_bb);
        llvm::Value* zero = llvm::ConstantInt::get(i64_ty_, 0);
        llvm::Value* lp = builder_.CreateInBoundsGEP(arr_ty, lhs_buf, {zero, idx});
        llvm::Value* rp = builder_.CreateInBoundsGEP(arr_ty, rhs_buf, {zero, idx});
        llvm::Type* elem_llvm = to_llvm_type(ty->elem);
        llvm::Value* lv = builder_.CreateLoad(elem_llvm, lp, "arr.eq.l");
        llvm::Value* rv = builder_.CreateLoad(elem_llvm, rp, "arr.eq.r");
        llvm::Value* elem_eq = emit_value_eq(ty->elem, lv, rv, fn);
        llvm::BasicBlock* elem_done_bb = builder_.GetInsertBlock();
        builder_.CreateCondBr(elem_eq, inc_bb, end_bb);

        builder_.SetInsertPoint(inc_bb);
        llvm::Value* next_idx = builder_.CreateAdd(idx, llvm::ConstantInt::get(i64_ty_, 1));
        idx->addIncoming(next_idx, inc_bb);
        builder_.CreateBr(cond_bb);

        builder_.SetInsertPoint(eq_true_bb);
        builder_.CreateBr(end_bb);

        builder_.SetInsertPoint(end_bb);
        auto* phi = builder_.CreatePHI(bool_ty_, 2, "arr.eq");
        phi->addIncoming(llvm::ConstantInt::getFalse(bool_ty_), elem_done_bb);
        phi->addIncoming(llvm::ConstantInt::getTrue(bool_ty_), eq_true_bb);
        return phi;
    }
    if (ty->is_struct() || ty->is_tuple()) {
        const size_t count = ty->is_struct() ? ty->struct_info->fields.size() : ty->tuple_elems.size();
        if (count == 0) {
            return llvm::ConstantInt::getTrue(bool_ty_);
        }
        auto elem_type = [&](size_t idx) -> const Type* {
            return ty->is_struct() ? ty->struct_info->fields[idx].type : ty->tuple_elems[idx];
        };
        if (count == 1) {
            llvm::Value* lf = builder_.CreateExtractValue(lhs, {0});
            llvm::Value* rf = builder_.CreateExtractValue(rhs, {0});
            return emit_value_eq(elem_type(0), lf, rf, fn);
        }
        auto* end_bb = llvm::BasicBlock::Create(*ctx_, "agg.eq.end", fn);
        std::vector<llvm::BasicBlock*> false_preds;
        false_preds.reserve(count - 1);
        llvm::Value* last_eq = nullptr;
        llvm::BasicBlock* last_bb = nullptr;
        for (size_t i = 0; i < count; ++i) {
            llvm::Value* lf = builder_.CreateExtractValue(lhs, {static_cast<unsigned>(i)});
            llvm::Value* rf = builder_.CreateExtractValue(rhs, {static_cast<unsigned>(i)});
            llvm::Value* eq = emit_value_eq(elem_type(i), lf, rf, fn);
            if (i + 1 < count) {
                false_preds.push_back(builder_.GetInsertBlock());
                auto* next_bb = llvm::BasicBlock::Create(*ctx_, "agg.eq.next", fn);
                builder_.CreateCondBr(eq, next_bb, end_bb);
                builder_.SetInsertPoint(next_bb);
            } else {
                last_eq = eq;
                last_bb = builder_.GetInsertBlock();
                builder_.CreateBr(end_bb);
            }
        }
        builder_.SetInsertPoint(end_bb);
        auto* phi = builder_.CreatePHI(bool_ty_, static_cast<unsigned>(count));
        for (llvm::BasicBlock* pred : false_preds) {
            phi->addIncoming(llvm::ConstantInt::getFalse(bool_ty_), pred);
        }
        phi->addIncoming(last_eq, last_bb);
        return phi;
    }
    return builder_.CreateICmpEQ(lhs, rhs);
}

// Orders strings by unsigned bytes, then by length, matching strings.compare.
llvm::Value* CodegenImpl::emit_string_order(TokenKind op, llvm::Value* lhs, llvm::Value* rhs) {
    llvm::Value* ldata = builder_.CreateExtractValue(lhs, 0);
    llvm::Value* llen = builder_.CreateExtractValue(lhs, 1);
    llvm::Value* rdata = builder_.CreateExtractValue(rhs, 0);
    llvm::Value* rlen = builder_.CreateExtractValue(rhs, 1);
    llvm::Value* shared = builder_.CreateSelect(builder_.CreateICmpSLT(llen, rlen), llen, rlen);
    llvm::Value* bytes = builder_.CreateCall(rt_memcmp_, {ldata, rdata, shared});
    llvm::Value* zero = llvm::ConstantInt::get(i32_ty_, 0);
    auto pred = [&] {
        switch (op) {
        case TokenKind::Lt: return llvm::CmpInst::ICMP_SLT;
        case TokenKind::Le: return llvm::CmpInst::ICMP_SLE;
        case TokenKind::Gt: return llvm::CmpInst::ICMP_SGT;
        default: return llvm::CmpInst::ICMP_SGE;
        }
    }();
    llvm::Value* by_bytes = builder_.CreateICmp(pred, bytes, zero);
    llvm::Value* by_len = builder_.CreateICmp(pred, llen, rlen);
    return builder_.CreateSelect(builder_.CreateICmpNE(bytes, zero), by_bytes, by_len);
}

llvm::Value* CodegenImpl::emit_eq_comparison(const Type* ty, llvm::Value* lhs, llvm::Value* rhs, FuncCtx& fctx) {
    return emit_value_eq(ty, lhs, rhs, fctx.fn);
}

void CodegenImpl::emit_switch_stmt(const Stmt& stmt, const SwitchStmt& node, FuncCtx& fctx) {
    fctx.scopes.emplace_back();
    if (node.init) {
        emit_stmt(*node.init, fctx);
    }
    const Type* tag_ty = sema_.stmt_types.at(&stmt);
    const auto& cases = sema_.resolved_switch_cases.at(&stmt).cases;

    auto* end_bb = llvm::BasicBlock::Create(*ctx_, "sw.end", fctx.fn);
    llvm::BasicBlock* default_bb = end_bb;
    std::vector<llvm::BasicBlock*> case_bbs;
    case_bbs.reserve(cases.size());
    for (size_t i = 0; i < cases.size(); ++i) {
        auto* cbb = llvm::BasicBlock::Create(*ctx_, cases[i]->is_default ? "sw.default" : "sw.case", fctx.fn);
        case_bbs.push_back(cbb);
        if (cases[i]->is_default) {
            default_bb = cbb;
        }
    }

    bool emitted_dispatch = false;

    // An enum with payloads: switch on its tag.
    if (node.tag && tag_ty->is_payload_enum()) {
        llvm::Value* tag_val = builder_.CreateExtractValue(emit_expr(node.tag.get(), fctx), 0, "enum.tag");
        auto* tag_int_ty = llvm::cast<llvm::IntegerType>(tag_val->getType());
        auto* sw = builder_.CreateSwitch(tag_val, default_bb, static_cast<unsigned>(cases.size()));
        std::unordered_set<uint64_t> seen_tags;
        for (size_t i = 0; i < cases.size(); ++i) {
            if (cases[i]->is_default) continue;
            for (const auto& ce : cases[i]->exprs) {
                const uint64_t tag = sema_.comptime_expr_values.at(ce.get()).struct_fields.at(0).u64_val;
                if (seen_tags.insert(tag).second) {
                    sw->addCase(llvm::ConstantInt::get(tag_int_ty, tag), case_bbs[i]);
                }
            }
        }
        emitted_dispatch = true;
    }

    // Constant integer switch -> LLVM SwitchInst.
    if (node.tag && tag_ty->is_integer()) {
        std::vector<std::pair<uint64_t, llvm::BasicBlock*>> int_cases;
        bool all_const_int = true;
        for (size_t i = 0; i < cases.size(); ++i) {
            if (cases[i]->is_default) continue;
            for (const auto& ce : cases[i]->exprs) {
                auto val = try_get_const_int(sema_, ce.get(), tag_ty);
                if (!val) {
                    all_const_int = false;
                    break;
                }
                int_cases.emplace_back(*val, case_bbs[i]);
            }
            if (!all_const_int) break;
        }
        if (all_const_int) {
            llvm::Value* tag_val = emit_expr(node.tag.get(), fctx);
            auto* int_ty = llvm::cast<llvm::IntegerType>(to_llvm_type(tag_ty));
            auto* sw = builder_.CreateSwitch(tag_val, default_bb, static_cast<unsigned>(int_cases.size()));
            std::unordered_set<llvm::ConstantInt*> seen_vals;
            for (const auto& [v, bb] : int_cases) {
                auto* ci = llvm::ConstantInt::get(int_ty, v, tag_ty->is_signed());
                if (seen_vals.insert(ci).second) {
                    sw->addCase(ci, bb);
                }
            }
            emitted_dispatch = true;
        }
    }

    // Constant string switch -> zero-copy tag slice + static open-addressed hash table (K >= 5) or inline checks.
    if (!emitted_dispatch && node.tag && tag_ty->is_string()) {
        struct StrCaseEntry {
            std::string_view key;
            size_t case_idx;
        };
        std::vector<StrCaseEntry> str_cases;
        std::unordered_set<std::string_view> seen_keys;
        bool all_const_str = true;
        size_t max_len = 0;
        for (size_t i = 0; i < cases.size(); ++i) {
            if (cases[i]->is_default) continue;
            for (const auto& ce : cases[i]->exprs) {
                auto s = try_get_const_str(sema_, ce.get());
                if (!s) {
                    all_const_str = false;
                    break;
                }
                if (seen_keys.insert(*s).second) {
                    max_len = std::max(max_len, s->size());
                    str_cases.push_back({*s, i});
                }
            }
            if (!all_const_str) break;
        }
        if (all_const_str) {
            llvm::Value* tag_ptr = nullptr;
            llvm::Value* tag_len = nullptr;
            bool zero_copy_slice = false;
            if (const auto* call = std::get_if<CallExpr>(&node.tag->node)) {
                if (auto cit = sema_.calls.find(call); cit != sema_.calls.end()) {
                    const ResolvedCall& rc = cit->second;
                    if (rc.kind == ResolvedCall::Kind::Conversion && rc.conversion_target &&
                        rc.conversion_target->is_string() && call->args.size() == 1) {
                        const Type* arg_ty = sema_.expr_types.at(call->args[0].get());
                        if (arg_ty && arg_ty->is_slice()) {
                            llvm::Value* slice_val = emit_expr(call->args[0].get(), fctx);
                            tag_ptr = builder_.CreateExtractValue(slice_val, 0, "sw.sptr");
                            tag_len = builder_.CreateExtractValue(slice_val, 1, "sw.slen");
                            zero_copy_slice = true;
                        }
                    }
                }
            }
            if (!zero_copy_slice) {
                llvm::Value* tag_val = emit_expr(node.tag.get(), fctx);
                tag_ptr = builder_.CreateExtractValue(tag_val, 0, "sw.sptr");
                tag_len = builder_.CreateExtractValue(tag_val, 1, "sw.slen");
            }

            if (str_cases.empty()) {
                builder_.CreateBr(default_bb);
            } else if (str_cases.size() >= 5) {
                size_t table_size = 1;
                const size_t min_size = str_cases.size() * 2;
                while (table_size < min_size) {
                    table_size <<= 1;
                }
                const uint64_t mask = static_cast<uint64_t>(table_size - 1);

                llvm::Value* case_id = nullptr;
                if (max_len <= 8) {
                    auto* entry_ty = llvm::StructType::get(*ctx_, {i64_ty_, i32_ty_, i32_ty_});
                    struct Slot {
                        uint64_t key_bits = 0;
                        uint32_t len = 0;
                        int32_t case_id = -1;
                    };
                    std::vector<Slot> table(table_size);
                    for (const auto& sc : str_cases) {
                        const uint64_t kb = pack_short_str_key(sc.key);
                        uint64_t slot = hash_short_str_key(kb, sc.key.size()) & mask;
                        while (table[slot].case_id >= 0) {
                            slot = (slot + 1) & mask;
                        }
                        table[slot] = Slot{kb, static_cast<uint32_t>(sc.key.size()), static_cast<int32_t>(sc.case_idx)};
                    }
                    std::vector<llvm::Constant*> elems;
                    elems.reserve(table_size);
                    for (const auto& s : table) {
                        elems.push_back(llvm::ConstantStruct::get(
                            entry_ty, {
                                          llvm::ConstantInt::get(i64_ty_, s.key_bits),
                                          llvm::ConstantInt::get(i32_ty_, s.len),
                                          llvm::ConstantInt::get(i32_ty_, static_cast<uint32_t>(s.case_id)),
                                      }));
                    }
                    auto* arr_ty = llvm::ArrayType::get(entry_ty, table_size);
                    auto* gv = new llvm::GlobalVariable(
                        *mod_, arr_ty, true, llvm::GlobalValue::InternalLinkage,
                        llvm::ConstantArray::get(arr_ty, elems), ".str_sw_short");
                    gv->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
                    case_id = builder_.CreateCall(
                        rt_str_switch_short_,
                        {tag_ptr, tag_len, gv, llvm::ConstantInt::get(i64_ty_, mask)},
                        "sw.cid");
                } else {
                    auto* entry_ty = llvm::StructType::get(*ctx_, {ptr_ty_, i32_ty_, i32_ty_});
                    struct Slot {
                        llvm::Constant* ptr = nullptr;
                        uint32_t len = 0;
                        int32_t case_id = -1;
                    };
                    std::vector<Slot> table(table_size);
                    for (const auto& sc : str_cases) {
                        uint64_t slot = hash_long_str_key(sc.key) & mask;
                        while (table[slot].case_id >= 0) {
                            slot = (slot + 1) & mask;
                        }
                        llvm::Constant* str_ptr = create_global_string(sc.key, ".str_sw_key");
                        table[slot] = Slot{str_ptr, static_cast<uint32_t>(sc.key.size()), static_cast<int32_t>(sc.case_idx)};
                    }
                    std::vector<llvm::Constant*> elems;
                    elems.reserve(table_size);
                    llvm::Constant* null_ptr = llvm::ConstantPointerNull::get(ptr_ty_);
                    for (const auto& s : table) {
                        elems.push_back(llvm::ConstantStruct::get(
                            entry_ty, {
                                          s.ptr ? s.ptr : null_ptr,
                                          llvm::ConstantInt::get(i32_ty_, s.len),
                                          llvm::ConstantInt::get(i32_ty_, static_cast<uint32_t>(s.case_id)),
                                      }));
                    }
                    auto* arr_ty = llvm::ArrayType::get(entry_ty, table_size);
                    auto* gv = new llvm::GlobalVariable(
                        *mod_, arr_ty, true, llvm::GlobalValue::InternalLinkage,
                        llvm::ConstantArray::get(arr_ty, elems), ".str_sw_long");
                    gv->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
                    case_id = builder_.CreateCall(
                        rt_str_switch_long_,
                        {tag_ptr, tag_len, gv, llvm::ConstantInt::get(i64_ty_, mask)},
                        "sw.cid");
                }

                auto* sw = builder_.CreateSwitch(case_id, default_bb, static_cast<unsigned>(cases.size()));
                for (size_t i = 0; i < cases.size(); ++i) {
                    if (!cases[i]->is_default) {
                        sw->addCase(llvm::ConstantInt::get(llvm::cast<llvm::IntegerType>(i32_ty_), i), case_bbs[i]);
                    }
                }
            } else {
                for (const auto& sc : str_cases) {
                    auto* next_bb = llvm::BasicBlock::Create(*ctx_, "sw.next", fctx.fn);
                    llvm::Value* len_eq = builder_.CreateICmpEQ(
                        tag_len, llvm::ConstantInt::get(i64_ty_, static_cast<uint64_t>(sc.key.size())));
                    if (sc.key.empty()) {
                        builder_.CreateCondBr(len_eq, case_bbs[sc.case_idx], next_bb);
                    } else {
                        auto* cmp_bb = llvm::BasicBlock::Create(*ctx_, "sw.scmp", fctx.fn);
                        builder_.CreateCondBr(len_eq, cmp_bb, next_bb);
                        builder_.SetInsertPoint(cmp_bb);
                        llvm::Constant* kptr = create_global_string(sc.key, ".str_sw_k");
                        llvm::Value* mc = builder_.CreateCall(
                            rt_memcmp_, {tag_ptr, kptr, llvm::ConstantInt::get(i64_ty_, sc.key.size())});
                        llvm::Value* eq = builder_.CreateICmpEQ(mc, llvm::ConstantInt::get(i32_ty_, 0));
                        builder_.CreateCondBr(eq, case_bbs[sc.case_idx], next_bb);
                    }
                    builder_.SetInsertPoint(next_bb);
                }
                builder_.CreateBr(default_bb);
            }
            emitted_dispatch = true;
        }
    }

    if (!emitted_dispatch && node.is_type_switch) {
        // Test each listed type in order against the dynamic type of the tag.
        llvm::Value* tag_val = emit_expr(node.tag.get(), fctx);
        llvm::Value* desc = emit_dynamic_type_desc(tag_val, tag_ty);
        llvm::Value* null_ptr = llvm::ConstantPointerNull::get(ptr_ty_);
        for (size_t i = 0; i < cases.size(); ++i) {
            if (cases[i]->is_default) continue;
            const SwitchCase& sc = *cases[i];
            std::vector<llvm::Value*> conds;
            if (sc.has_nil) {
                conds.push_back(builder_.CreateICmpEQ(desc, null_ptr, "tsw.nil"));
            }
            for (const Type* ty : sema_.type_switch_cases.at(&sc)) {
                if (!ty->is_interface()) {
                    conds.push_back(builder_.CreateICmpEQ(desc, get_or_create_type_desc(ty), "tsw.is"));
                } else if (!tag_ty->is_any() && type_satisfies_interface(tag_ty, ty, sema_, any_package_id)) {
                    // Every value of the tag's type implements ty, so only nil fails.
                    conds.push_back(builder_.CreateICmpNE(desc, null_ptr, "tsw.impl"));
                } else {
                    llvm::Value* itab = emit_find_itab(desc, ty, fctx.pkg_id);
                    conds.push_back(builder_.CreateICmpNE(itab, null_ptr, "tsw.impl"));
                    if (sc.binds && !sc.has_nil && sc.types.size() == 1) {
                        fctx.type_switch_itabs[sc.body.front().get()] = itab;
                    }
                }
            }
            auto* next_case_bb = llvm::BasicBlock::Create(*ctx_, "tsw.next", fctx.fn);
            for (size_t j = 0; j < conds.size(); ++j) {
                const bool is_last = j + 1 == conds.size();
                llvm::BasicBlock* false_bb = is_last ? next_case_bb : llvm::BasicBlock::Create(*ctx_, "tsw.or", fctx.fn);
                builder_.CreateCondBr(conds[j], case_bbs[i], false_bb);
                if (!is_last) {
                    builder_.SetInsertPoint(false_bb);
                }
            }
            if (conds.empty()) {
                builder_.CreateBr(next_case_bb);
            }
            builder_.SetInsertPoint(next_case_bb);
        }
        builder_.CreateBr(default_bb);
        emitted_dispatch = true;
    }

    if (!emitted_dispatch) {
        llvm::Value* tag_val = node.tag ? emit_expr(node.tag.get(), fctx) : nullptr;
        for (size_t i = 0; i < cases.size(); ++i) {
            if (cases[i]->is_default) continue;
            auto* next_case_bb = llvm::BasicBlock::Create(*ctx_, "sw.next", fctx.fn);
            for (size_t j = 0; j < cases[i]->exprs.size(); ++j) {
                llvm::Value* ce_val = emit_expr(cases[i]->exprs[j].get(), fctx);
                llvm::Value* cond = node.tag ? emit_eq_comparison(tag_ty, tag_val, ce_val, fctx) : ce_val;
                bool is_last_expr = (j + 1 == cases[i]->exprs.size());
                llvm::BasicBlock* false_bb = is_last_expr
                                                 ? next_case_bb
                                                 : llvm::BasicBlock::Create(*ctx_, "sw.or", fctx.fn);
                builder_.CreateCondBr(cond, case_bbs[i], false_bb);
                if (!is_last_expr) {
                    builder_.SetInsertPoint(false_bb);
                }
            }
            builder_.SetInsertPoint(next_case_bb);
        }
        builder_.CreateBr(default_bb);
    }

    std::vector<uint64_t> switch_temps;
    switch_temps.swap(fctx.active_temp_slots);
    auto clear_switch_temps = [&]() {
        if (switch_temps.empty()) return;
        llvm::Value* null_ptr = llvm::ConstantPointerNull::get(ptr_ty_);
        for (uint64_t slot : switch_temps) {
            builder_.CreateStore(null_ptr, get_root_slot_ptr(fctx, slot));
        }
    };

    fctx.loop_stack.push_back(LoopTarget{end_bb, nullptr, fctx.scopes.size()});
    for (size_t i = 0; i < cases.size(); ++i) {
        builder_.SetInsertPoint(case_bbs[i]);
        clear_switch_temps();
        fctx.scopes.emplace_back();
        for (const auto& bs : cases[i]->body) {
            if (builder_.GetInsertBlock()->hasTerminator()) {
                break;
            }
            emit_stmt(*bs, fctx);
        }
        if (!builder_.GetInsertBlock()->hasTerminator()) {
            clear_scope_roots(fctx, fctx.scopes.back());
            builder_.CreateBr(end_bb);
        }
        fctx.scopes.pop_back();
    }
    fctx.loop_stack.pop_back();

    if (!end_bb->use_empty()) {
        builder_.SetInsertPoint(end_bb);
        clear_switch_temps();
        clear_scope_roots(fctx, fctx.scopes.back());
    } else {
        end_bb->eraseFromParent();
    }
    fctx.scopes.pop_back();
}

// Returns err_val from the current function, with zero values for any other results.
void CodegenImpl::emit_error_return(llvm::Value* err_val, FuncCtx& fctx) {
    llvm::Value* ret_agg = nullptr;
    if (fctx.return_type == sema_.types.error_t()) {
        ret_agg = err_val;
    } else {
        ret_agg = llvm::Constant::getNullValue(to_llvm_type(fctx.return_type));
        unsigned ret_err_idx = static_cast<unsigned>(fctx.return_type->tuple_elems.size() - 1);
        ret_agg = builder_.CreateInsertValue(ret_agg, err_val, ret_err_idx);
    }
    if (fctx.iter_state_ptr != nullptr) {
        builder_.CreateStore(ret_agg, fctx.iter_ret_box_ptr);
        builder_.CreateStore(builder_.getInt1(true), fctx.iter_ret_flag_ptr);
        builder_.CreateStore(llvm::ConstantInt::get(i32_ty_, 1), fctx.iter_state_ptr);
        emit_pop_frame_if_needed(fctx);
        builder_.CreateRet(builder_.getInt1(false));
    } else if (fctx.has_defers) {
        builder_.CreateStore(ret_agg, get_var_addr(*fctx.ret_storage));
        sync_struct_roots(fctx, *fctx.ret_storage);
        if (!fctx.active_temp_slots.empty()) {
            llvm::Value* null_ptr = llvm::ConstantPointerNull::get(ptr_ty_);
            for (uint64_t slot : fctx.active_temp_slots) {
                builder_.CreateStore(null_ptr, get_root_slot_ptr(fctx, slot));
            }
        }
        builder_.CreateBr(fctx.defer_exit_bb);
    } else {
        emit_pop_frame_if_needed(fctx);
        builder_.CreateRet(ret_agg);
    }
}

void CodegenImpl::emit_push_iter_for_range(const Stmt& stmt, const ForRangeStmt& node, FuncCtx& fctx) {
    const PushIterInfo& pi = sema_.push_iters.at(&stmt);
    const Type* iter_ty = pi.iter_type;
    const auto& captures = pi.captures;
    const auto& yield_params = iter_ty->func_params[0]->func_params;
    const Type* k_ty = !yield_params.empty() ? yield_params[0] : nullptr;
    const Type* v_ty = yield_params.size() >= 2 ? yield_params[1] : nullptr;
    const bool bind_key = node.has_key && node.key_name != "_";
    const bool bind_val = node.val_name.has_value() && *node.val_name != "_";

    llvm::Value* iter_val = emit_expr(node.iterable.get(), fctx);
    llvm::Value* iter_fn = builder_.CreateExtractValue(iter_val, 0, "iter.fn");
    llvm::Value* iter_env = builder_.CreateExtractValue(iter_val, 1, "iter.env");
    llvm::Value* is_nil = builder_.CreateICmpEQ(
        iter_fn, llvm::ConstantPointerNull::get(ptr_ty_), "iter.nil");
    auto* nil_bb = llvm::BasicBlock::Create(*ctx_, "iter.nil", fctx.fn);
    auto* non_nil_bb = llvm::BasicBlock::Create(*ctx_, "iter.ok", fctx.fn);
    builder_.CreateCondBr(is_nil, nil_bb, non_nil_bb);

    builder_.SetInsertPoint(nil_bb);
    {
        SpanScope span_scope(*this, fctx, node.iterable->span);
        builder_.CreateCall(range_iter_panic_,
                            {llvm::ConstantInt::get(i64_ty_, 0), site_location(fctx, node.iterable->span)});
        builder_.CreateUnreachable();
    }

    builder_.SetInsertPoint(non_nil_bb);
    std::vector<uint64_t> saved_range_temps;
    saved_range_temps.swap(fctx.active_temp_slots);

    const bool has_ret_box = pi.may_return && fctx.return_type != nullptr && !fctx.return_type->is_void();
    const bool has_caller_loc = fctx.caller_loc != nullptr;
    std::vector<llvm::Type*> env_fields{i32_ty_}; // field 0: state (0=ready, 1=stopped, 2=exited, 3=running)
    std::vector<unsigned> traced_indices;
    for (size_t i = 0; i < captures.size(); ++i) {
        traced_indices.push_back(static_cast<unsigned>(env_fields.size()));
        env_fields.push_back(ptr_ty_);
    }
    unsigned ret_flag_idx = 0;
    unsigned ret_box_idx = 0;
    unsigned defer_head_idx = 0;
    unsigned caller_loc_idx = 0;
    if (pi.may_return) {
        ret_flag_idx = static_cast<unsigned>(env_fields.size());
        env_fields.push_back(ptr_ty_);
        if (has_ret_box) {
            ret_box_idx = static_cast<unsigned>(env_fields.size());
            traced_indices.push_back(ret_box_idx);
            env_fields.push_back(ptr_ty_);
        }
    }
    if (pi.has_defer) {
        defer_head_idx = static_cast<unsigned>(env_fields.size());
        env_fields.push_back(ptr_ty_);
    }
    if (has_caller_loc) {
        caller_loc_idx = static_cast<unsigned>(env_fields.size());
        env_fields.push_back(ptr_ty_);
    }

    auto* env_st = llvm::StructType::get(*ctx_, env_fields, false);
    const llvm::StructLayout* env_layout = mod_->getDataLayout().getStructLayout(env_st);
    std::vector<uint64_t> offsets;
    offsets.reserve(traced_indices.size());
    for (unsigned idx : traced_indices) {
        offsets.push_back(env_layout->getElementOffset(idx));
    }
    const uint64_t cid = closure_counter_++;
    const uint64_t env_sz = mod_->getDataLayout().getTypeAllocSize(env_st);
    llvm::Constant* env_desc = create_type_desc_from_offsets(
        std::format("IterEnv_{}", cid), env_sz, offsets);
    report_heap_escape(diag_.file(), stmt.span, "range iterator environment", "passed to iterator function");
    llvm::Value* env_ptr = emit_gc_alloc_size(fctx, env_sz, env_desc, "iter.env");
    llvm::Value* env_state_ptr = builder_.CreateStructGEP(env_st, env_ptr, 0, "iter.state");
    builder_.CreateStore(llvm::ConstantInt::get(i32_ty_, 0), env_state_ptr);

    const uint64_t env_slot = fctx.var_root_count + fctx.push_iter_env_slots.at(&stmt);
    builder_.CreateStore(env_ptr, get_root_slot_ptr(fctx, env_slot));
    fctx.active_temp_slots.push_back(env_slot);

    for (size_t i = 0; i < captures.size(); ++i) {
        const VarStorage& outer_vs = fctx.decl_storage.at(captures[i].decl_node);
        llvm::Value* box_ptr = builder_.CreateLoad(ptr_ty_, outer_vs.ptr, "cap.box");
        llvm::Value* dst = builder_.CreateStructGEP(env_st, env_ptr, static_cast<unsigned>(1 + i));
        builder_.CreateStore(box_ptr, dst);
    }

    llvm::Value* ret_flag_ptr = nullptr;
    llvm::Value* ret_box_ptr = nullptr;
    if (pi.may_return) {
        if (fctx.iter_ret_flag_ptr != nullptr) {
            ret_flag_ptr = fctx.iter_ret_flag_ptr;
        } else {
            ret_flag_ptr = create_entry_alloca(fctx, bool_ty_, "iter.ret_flag");
            builder_.CreateStore(builder_.getInt1(false), ret_flag_ptr);
        }
        builder_.CreateStore(ret_flag_ptr, builder_.CreateStructGEP(env_st, env_ptr, ret_flag_idx));
        if (has_ret_box) {
            ret_box_ptr = fctx.iter_ret_box_ptr != nullptr
                              ? fctx.iter_ret_box_ptr
                              : emit_gc_alloc_inline(fctx, fctx.return_type,
                                                     get_or_create_type_desc(fctx.return_type), "iter.ret_box");
            builder_.CreateStore(ret_box_ptr, builder_.CreateStructGEP(env_st, env_ptr, ret_box_idx));
        }
    }
    if (pi.has_defer) {
        llvm::Value* defer_head =
            fctx.iter_defer_head_ptr != nullptr ? fctx.iter_defer_head_ptr : fctx.defer_head_ptr;
        builder_.CreateStore(defer_head, builder_.CreateStructGEP(env_st, env_ptr, defer_head_idx));
    }
    if (has_caller_loc) {
        builder_.CreateStore(fctx.caller_loc, builder_.CreateStructGEP(env_st, env_ptr, caller_loc_idx));
    }

    std::vector<llvm::Type*> yield_llvm_params{ptr_ty_};
    for (const Type* yp : yield_params) {
        yield_llvm_params.push_back(to_llvm_type(yp));
    }
    auto* yield_fty = llvm::FunctionType::get(bool_ty_, yield_llvm_params, false);
    auto* yield_fn = llvm::Function::Create(
        yield_fty, llvm::Function::InternalLinkage,
        std::format("__baf_iter_yield_{}", cid), *mod_);
    llvm::Constant* loop_loc = site_location(fctx, stmt.span);

    {
        llvm::IRBuilderBase::InsertPointGuard guard(builder_);
        FuncCtx child_fctx;
        child_fctx.pkg_id = fctx.pkg_id;
        child_fctx.fn = yield_fn;
        child_fctx.return_type = fctx.return_type;
        child_fctx.loc_function = fctx.loc_function;
        child_fctx.cur_span = stmt.span;
        child_fctx.end_loc = stmt.span.end;

        // Prescan body first (defers attach to the enclosing function, not yield).
        if (bind_key) {
            child_fctx.var_root_count += count_var_roots(&stmt, k_ty);
        }
        if (bind_val) {
            child_fctx.var_root_count += count_var_roots(&node.val_name, v_ty);
        }
        for (const auto& s : node.body->stmts) {
            prescan_stmt(s.get(), child_fctx);
        }
        child_fctx.has_defers = false;

        const bool needs_gc = !captures.empty() || has_ret_box || pi.has_defer ||
                              child_fctx.var_root_count > 0 || child_fctx.temp_root_count > 0 ||
                              block_may_gc(*node.body);
        if (needs_gc) {
            child_fctx.var_root_count += 1; // %env slot
            child_fctx.root_count = child_fctx.var_root_count + child_fctx.temp_root_count;
        }

        auto* entry_bb = llvm::BasicBlock::Create(*ctx_, "entry", yield_fn);
        auto* ready_bb = llvm::BasicBlock::Create(*ctx_, "iter.ready", yield_fn);
        auto* panic_stopped_bb = llvm::BasicBlock::Create(*ctx_, "iter.panic_stopped", yield_fn);
        auto* panic_exited_bb = llvm::BasicBlock::Create(*ctx_, "iter.panic_exited", yield_fn);
        auto* panic_reent_bb = llvm::BasicBlock::Create(*ctx_, "iter.panic_reent", yield_fn);
        auto* cont_bb = llvm::BasicBlock::Create(*ctx_, "iter.cont", yield_fn);
        auto* break_bb = llvm::BasicBlock::Create(*ctx_, "iter.break", yield_fn);

        builder_.SetInsertPoint(entry_bb);
        builder_.SetCurrentDebugLocation({});
        if (fctx.di_scope != nullptr) {
            begin_debug_function(child_fctx, yield_fn, diag_.file(),
                                 std::format("{}.iter{}", fctx.loc_function, ++fctx.closure_count),
                                 stmt.span.start, nullptr);
        }
        setup_gc_frame_and_defers(child_fctx, needs_gc);

        auto arg_it = yield_fn->arg_begin();
        llvm::Value* env_arg = &*arg_it++;
        env_arg->setName("env");
        llvm::Value* state_ptr = builder_.CreateStructGEP(env_st, env_arg, 0, "iter.state");
        llvm::Value* cur_state = builder_.CreateLoad(i32_ty_, state_ptr, "iter.state_val");
        auto* sw = builder_.CreateSwitch(cur_state, panic_reent_bb, 3);
        sw->addCase(builder_.getInt32(0), ready_bb);
        sw->addCase(builder_.getInt32(1), panic_stopped_bb);
        sw->addCase(builder_.getInt32(2), panic_exited_bb);

        builder_.SetInsertPoint(panic_stopped_bb);
        builder_.CreateCall(range_iter_panic_, {llvm::ConstantInt::get(i64_ty_, 1), loop_loc});
        builder_.CreateUnreachable();

        builder_.SetInsertPoint(panic_exited_bb);
        builder_.CreateCall(range_iter_panic_, {llvm::ConstantInt::get(i64_ty_, 2), loop_loc});
        builder_.CreateUnreachable();

        builder_.SetInsertPoint(panic_reent_bb);
        builder_.CreateCall(range_iter_panic_, {llvm::ConstantInt::get(i64_ty_, 3), loop_loc});
        builder_.CreateUnreachable();

        builder_.SetInsertPoint(ready_bb);
        builder_.CreateStore(llvm::ConstantInt::get(i32_ty_, 3), state_ptr);
        child_fctx.iter_state_ptr = state_ptr;
        if (pi.may_return) {
            child_fctx.iter_ret_flag_ptr = builder_.CreateLoad(
                ptr_ty_, builder_.CreateStructGEP(env_st, env_arg, ret_flag_idx), "iter.ret_flag_ptr");
            if (has_ret_box) {
                child_fctx.iter_ret_box_ptr = builder_.CreateLoad(
                    ptr_ty_, builder_.CreateStructGEP(env_st, env_arg, ret_box_idx), "iter.ret_box_ptr");
            }
        }
        if (pi.has_defer) {
            child_fctx.iter_defer_head_ptr = builder_.CreateLoad(
                ptr_ty_, builder_.CreateStructGEP(env_st, env_arg, defer_head_idx), "iter.defer_head");
        }
        if (has_caller_loc) {
            child_fctx.caller_loc = builder_.CreateLoad(
                ptr_ty_, builder_.CreateStructGEP(env_st, env_arg, caller_loc_idx), "caller.loc");
        }

        child_fctx.scopes.emplace_back();
        for (size_t i = 0; i < captures.size(); ++i) {
            llvm::Value* cap_slot = builder_.CreateStructGEP(
                env_st, env_arg, static_cast<unsigned>(1 + i), "cap." + captures[i].name);
            declare_debug_capture(child_fctx, captures[i].name, captures[i].type,
                                  static_cast<unsigned>(1 + i), stmt.span);
            VarStorage cvs{captures[i].type, cap_slot, false, false, 0, 0, true};
            child_fctx.scopes.back().emplace(captures[i].name, cvs);
            child_fctx.decl_storage[captures[i].decl_node] = cvs;
        }
        if (!yield_params.empty()) {
            llvm::Value* key_arg = &*arg_it++;
            if (bind_key) {
                key_arg->setName(node.key_name);
                VarStorage key_vs = alloc_local_var(child_fctx, node.key_name, k_ty, &stmt, stmt.span, 1);
                if (key_vs.is_escaped_box && report_escapes_) {
                    report_heap_escape(diag_.file(), stmt.span, std::format("variable '{}'", node.key_name),
                                       "per-iteration box");
                }
                builder_.CreateStore(key_arg, get_var_addr(key_vs));
                sync_struct_roots(child_fctx, key_vs);
                child_fctx.scopes.back().emplace(node.key_name, key_vs);
                child_fctx.decl_storage[&stmt] = key_vs;
            }
        }
        if (yield_params.size() >= 2) {
            llvm::Value* val_arg = &*arg_it++;
            if (bind_val) {
                val_arg->setName(*node.val_name);
                VarStorage val_vs = alloc_local_var(child_fctx, *node.val_name, v_ty, &node.val_name, stmt.span, 2);
                if (val_vs.is_escaped_box && report_escapes_) {
                    report_heap_escape(diag_.file(), stmt.span, std::format("variable '{}'", *node.val_name),
                                       "per-iteration box");
                }
                builder_.CreateStore(val_arg, get_var_addr(val_vs));
                sync_struct_roots(child_fctx, val_vs);
                child_fctx.scopes.back().emplace(*node.val_name, val_vs);
                child_fctx.decl_storage[&node.val_name] = val_vs;
            }
        }

        child_fctx.loop_stack.push_back(LoopTarget{break_bb, cont_bb, child_fctx.scopes.size()});
        emit_block(*node.body, child_fctx);
        if (!builder_.GetInsertBlock()->hasTerminator()) {
            builder_.CreateBr(cont_bb);
        }
        child_fctx.loop_stack.pop_back();

        if (!cont_bb->use_empty()) {
            builder_.SetInsertPoint(cont_bb);
            builder_.CreateStore(llvm::ConstantInt::get(i32_ty_, 0), state_ptr);
            emit_pop_frame_if_needed(child_fctx);
            builder_.CreateRet(builder_.getInt1(true));
        } else {
            cont_bb->eraseFromParent();
        }
        if (!break_bb->use_empty()) {
            builder_.SetInsertPoint(break_bb);
            builder_.CreateStore(llvm::ConstantInt::get(i32_ty_, 1), state_ptr);
            emit_pop_frame_if_needed(child_fctx);
            builder_.CreateRet(builder_.getInt1(false));
        } else {
            break_bb->eraseFromParent();
        }
    }

    llvm::Value* yield_clos = llvm::UndefValue::get(baf_closure_ty_);
    yield_clos = builder_.CreateInsertValue(yield_clos, yield_fn, 0);
    yield_clos = builder_.CreateInsertValue(yield_clos, env_ptr, 1);

    llvm::Type* iter_ret_ty = node.is_try ? to_llvm_type(sema_.types.error_t()) : void_ty_;
    auto* call_fty = llvm::FunctionType::get(iter_ret_ty, {ptr_ty_, baf_closure_ty_}, false);
    llvm::Value* iter_err = builder_.CreateCall(call_fty, iter_fn, {iter_env, yield_clos});
    builder_.CreateStore(llvm::ConstantInt::get(i32_ty_, 2), env_state_ptr);
    fctx.active_temp_slots.insert(
        fctx.active_temp_slots.end(), saved_range_temps.begin(), saved_range_temps.end());

    if (node.is_try) {
        const auto is_error = [&](llvm::Value* err) {
            return builder_.CreateICmpNE(builder_.CreateExtractValue(err, 0),
                                         llvm::ConstantPointerNull::get(ptr_ty_), "iter.is_err");
        };
        auto* failed_bb = llvm::BasicBlock::Create(*ctx_, "iter.failed", fctx.fn);
        auto* done_bb = llvm::BasicBlock::Create(*ctx_, "iter.done", fctx.fn);
        if (pi.may_return) {
            // An error that the body returned wins. Any other result is replaced by the iterator's error.
            auto* propagate_bb = llvm::BasicBlock::Create(*ctx_, "iter.propagate", fctx.fn);
            auto* body_ret_bb = llvm::BasicBlock::Create(*ctx_, "iter.body_ret", fctx.fn);
            builder_.CreateCondBr(is_error(iter_err), failed_bb, done_bb);
            builder_.SetInsertPoint(failed_bb);
            builder_.CreateCondBr(builder_.CreateLoad(bool_ty_, ret_flag_ptr), body_ret_bb, propagate_bb);
            builder_.SetInsertPoint(body_ret_bb);
            llvm::Value* body_err = builder_.CreateLoad(to_llvm_type(fctx.return_type), ret_box_ptr);
            if (fctx.return_type != sema_.types.error_t()) {
                body_err = builder_.CreateExtractValue(
                    body_err, static_cast<unsigned>(fctx.return_type->tuple_elems.size() - 1));
            }
            builder_.CreateCondBr(is_error(body_err), done_bb, propagate_bb);
            builder_.SetInsertPoint(propagate_bb);
        } else {
            builder_.CreateCondBr(is_error(iter_err), failed_bb, done_bb);
            builder_.SetInsertPoint(failed_bb);
        }
        emit_error_return(iter_err, fctx);
        builder_.SetInsertPoint(done_bb);
    }

    auto* end_bb = llvm::BasicBlock::Create(*ctx_, "iter.end", fctx.fn);
    if (pi.may_return) {
        auto* ret_bb = llvm::BasicBlock::Create(*ctx_, "iter.ret", fctx.fn);
        llvm::Value* did_return = builder_.CreateLoad(bool_ty_, ret_flag_ptr, "iter.did_ret");
        builder_.CreateCondBr(did_return, ret_bb, end_bb);

        builder_.SetInsertPoint(ret_bb);
        if (fctx.iter_state_ptr != nullptr) {
            builder_.CreateStore(llvm::ConstantInt::get(i32_ty_, 1), fctx.iter_state_ptr);
            emit_pop_frame_if_needed(fctx);
            builder_.CreateRet(builder_.getInt1(false));
        } else {
            llvm::Value* ret_val = nullptr;
            if (has_ret_box) {
                ret_val = builder_.CreateLoad(to_llvm_type(fctx.return_type), ret_box_ptr, "iter.ret_val");
            }
            if (fctx.has_defers) {
                if (ret_val != nullptr) {
                    builder_.CreateStore(ret_val, get_var_addr(*fctx.ret_storage));
                    sync_struct_roots(fctx, *fctx.ret_storage);
                }
                llvm::Value* null_ptr = llvm::ConstantPointerNull::get(ptr_ty_);
                for (uint64_t slot : fctx.active_temp_slots) {
                    builder_.CreateStore(null_ptr, get_root_slot_ptr(fctx, slot));
                }
                builder_.CreateBr(fctx.defer_exit_bb);
            } else {
                emit_pop_frame_if_needed(fctx);
                if (ret_val != nullptr) {
                    builder_.CreateRet(ret_val);
                } else {
                    builder_.CreateRetVoid();
                }
            }
        }
    } else {
        builder_.CreateBr(end_bb);
    }

    builder_.SetInsertPoint(end_bb);
    clear_temp_roots(fctx);
}

void CodegenImpl::emit_for_range(const Stmt& stmt, const ForRangeStmt& node, FuncCtx& fctx) {
    const Type* iter_ty = sema_.stmt_types.at(&stmt);
    if (iter_ty->is_func()) {
        emit_push_iter_for_range(stmt, node, fctx);
        return;
    }
    const bool has_val = node.val_name.has_value() && *node.val_name != "_";
    // Ranging over an array reads a copy of it, which is needed only for the values.
    llvm::Value* iter_val = nullptr;
    if (!iter_ty->is_array() || has_val || expr_may_have_effects(node.iterable.get())) {
        iter_val = emit_expr(node.iterable.get(), fctx);
    }
    llvm::Value* array_copy = nullptr;
    if (iter_ty->is_array() && has_val) {
        // The iterable's temporary roots keep the copy's references alive.
        array_copy = create_entry_alloca(fctx, to_llvm_type(iter_ty), "range.array");
        builder_.CreateStore(iter_val, array_copy);
    }
    std::vector<uint64_t> saved_range_temps;
    saved_range_temps.swap(fctx.active_temp_slots);

    fctx.scopes.emplace_back();
    const Type* k_ty = iter_ty->is_map() ? iter_ty->key
                                         : (iter_ty->is_plain_integer() ? iter_ty : sema_.types.i64_t());
    const Type* v_ty = iter_ty->is_slice() || iter_ty->is_array()
                           ? iter_ty->elem
                           : (iter_ty->is_map() ? iter_ty->val : sema_.types.u8_t());

    std::optional<VarStorage> key_vs;
    std::optional<VarStorage> val_vs;
    if (node.has_key && node.key_name != "_") {
        key_vs = alloc_local_var(fctx, node.key_name, k_ty, &stmt, stmt.span);
        if (key_vs->is_escaped_box && report_escapes_) {
            report_heap_escape(diag_.file(), stmt.span, std::format("variable '{}'", node.key_name),
                               "per-iteration box");
        }
        fctx.scopes.back().emplace(node.key_name, *key_vs);
        fctx.decl_storage[&stmt] = *key_vs;
    }
    if (node.val_name.has_value() && *node.val_name != "_") {
        val_vs = alloc_local_var(fctx, *node.val_name, v_ty, &node.val_name, stmt.span);
        if (val_vs->is_escaped_box && report_escapes_) {
            report_heap_escape(diag_.file(), stmt.span, std::format("variable '{}'", *node.val_name),
                               "per-iteration box");
        }
        fctx.scopes.back().emplace(*node.val_name, *val_vs);
        fctx.decl_storage[&node.val_name] = *val_vs;
    }

    auto* cond_bb = llvm::BasicBlock::Create(*ctx_, "range.cond", fctx.fn);
    auto* body_bb = llvm::BasicBlock::Create(*ctx_, "range.body", fctx.fn);
    auto* post_bb = llvm::BasicBlock::Create(*ctx_, "range.post", fctx.fn);
    auto* end_bb = llvm::BasicBlock::Create(*ctx_, "range.end", fctx.fn);

    if (iter_ty->is_plain_integer()) {
        llvm::Type* int_llvm = to_llvm_type(iter_ty);
        llvm::Value* zero = llvm::ConstantInt::get(int_llvm, 0);
        llvm::Value* one = llvm::ConstantInt::get(int_llvm, 1);
        llvm::Value* empty = iter_ty->is_signed()
                                 ? builder_.CreateICmpSLE(iter_val, zero, "range.empty")
                                 : builder_.CreateICmpEQ(iter_val, zero, "range.empty");
        builder_.CreateCondBr(empty, end_bb, cond_bb);

        builder_.SetInsertPoint(cond_bb);
        llvm::Value* last_val = builder_.CreateSub(iter_val, one, "range.last");
        llvm::AllocaInst* idx_alloca = create_entry_alloca(fctx, int_llvm, "range.idx");
        builder_.CreateStore(zero, idx_alloca);
        builder_.CreateBr(body_bb);

        builder_.SetInsertPoint(body_bb);
        llvm::Value* cur_idx = builder_.CreateLoad(int_llvm, idx_alloca);
        if (key_vs.has_value()) {
            if (key_vs->is_escaped_box) {
                llvm::Value* box = builder_.CreateCall(gc_alloc_, {get_or_create_type_desc(k_ty)}, "rk.box");
                builder_.CreateStore(box, key_vs->ptr);
            }
            builder_.CreateStore(cur_idx, get_var_addr(*key_vs));
        }

        fctx.loop_stack.push_back(LoopTarget{end_bb, post_bb, fctx.scopes.size()});
        emit_block(*node.body, fctx);
        if (!builder_.GetInsertBlock()->hasTerminator()) {
            builder_.CreateBr(post_bb);
        }
        fctx.loop_stack.pop_back();

        auto* next_bb = llvm::BasicBlock::Create(*ctx_, "range.next", fctx.fn);
        builder_.SetInsertPoint(post_bb);
        llvm::Value* cur_post = builder_.CreateLoad(int_llvm, idx_alloca);
        builder_.CreateCondBr(builder_.CreateICmpEQ(cur_post, last_val), end_bb, next_bb);

        builder_.SetInsertPoint(next_bb);
        builder_.CreateStore(builder_.CreateAdd(cur_post, one), idx_alloca);
        emit_safepoint_poll(fctx);
        builder_.CreateBr(body_bb);
    } else if (iter_ty->is_slice() || iter_ty->is_string() || iter_ty->is_array()) {
        llvm::Value* data_ptr = nullptr;
        llvm::Value* len_val = nullptr;
        if (iter_ty->is_array()) {
            data_ptr = array_copy;
            len_val = llvm::ConstantInt::get(i64_ty_, iter_ty->array_len);
        } else {
            data_ptr = builder_.CreateExtractValue(iter_val, 0, "range.data");
            len_val = builder_.CreateExtractValue(iter_val, 1, "range.len");
        }
        llvm::AllocaInst* idx_alloca = create_entry_alloca(fctx, i64_ty_, "range.idx");
        builder_.CreateStore(llvm::ConstantInt::get(i64_ty_, 0), idx_alloca);

        builder_.CreateBr(cond_bb);
        builder_.SetInsertPoint(cond_bb);
        llvm::Value* cur_idx = builder_.CreateLoad(i64_ty_, idx_alloca);
        llvm::Value* has_more = builder_.CreateICmpSLT(cur_idx, len_val);
        builder_.CreateCondBr(has_more, body_bb, end_bb);

        builder_.SetInsertPoint(body_bb);
        if (key_vs.has_value()) {
            if (key_vs->is_escaped_box) {
                llvm::Value* box = builder_.CreateCall(gc_alloc_, {get_or_create_type_desc(k_ty)}, "rk.box");
                builder_.CreateStore(box, key_vs->ptr);
            }
            builder_.CreateStore(cur_idx, get_var_addr(*key_vs));
        }
        if (val_vs.has_value()) {
            if (val_vs->is_escaped_box) {
                llvm::Value* box = builder_.CreateCall(gc_alloc_, {get_or_create_type_desc(v_ty)}, "rv.box");
                builder_.CreateStore(box, val_vs->ptr);
            }
            llvm::Type* elem_llvm = to_llvm_type(v_ty);
            llvm::Value* elem_ptr = builder_.CreateInBoundsGEP(elem_llvm, data_ptr, cur_idx);
            llvm::Value* elem_val = builder_.CreateLoad(elem_llvm, elem_ptr);
            builder_.CreateStore(elem_val, get_var_addr(*val_vs));
            sync_struct_roots(fctx, *val_vs);
        }

        fctx.loop_stack.push_back(LoopTarget{end_bb, post_bb, fctx.scopes.size()});
        emit_block(*node.body, fctx);
        if (!builder_.GetInsertBlock()->hasTerminator()) {
            builder_.CreateBr(post_bb);
        }
        fctx.loop_stack.pop_back();

        builder_.SetInsertPoint(post_bb);
        llvm::Value* next_idx = builder_.CreateAdd(
            builder_.CreateLoad(i64_ty_, idx_alloca), llvm::ConstantInt::get(i64_ty_, 1));
        builder_.CreateStore(next_idx, idx_alloca);
        emit_safepoint_poll(fctx);
        builder_.CreateBr(cond_bb);
    } else {
        // Map range loop
        llvm::AllocaInst* index = create_entry_alloca(fctx, i64_ty_, "range.map_index");
        builder_.CreateStore(llvm::ConstantInt::get(i64_ty_, 0), index);

        builder_.CreateBr(cond_bb);
        builder_.SetInsertPoint(cond_bb);
        llvm::Value* slot = emit_map_call(iter_ty, &MapFuncs::next, {iter_val, builder_.CreateLoad(i64_ty_, index)},
                                          "range.slot");
        builder_.CreateCondBr(builder_.CreateICmpSGE(slot, llvm::ConstantInt::get(i64_ty_, 0)), body_bb, end_bb);

        builder_.SetInsertPoint(body_bb);
        builder_.CreateStore(builder_.CreateAdd(slot, llvm::ConstantInt::get(i64_ty_, 1)), index);
        for (const auto& [var, type] : {std::pair(&key_vs, k_ty), std::pair(&val_vs, v_ty)}) {
            if (var->has_value() && (*var)->is_escaped_box) {
                builder_.CreateStore(builder_.CreateCall(gc_alloc_, {get_or_create_type_desc(type)}, "range.box"),
                                     (*var)->ptr);
            }
        }
        // The allocations can pause this task, so find the entry after them.
        llvm::Value* entry = emit_map_call(iter_ty, &MapFuncs::entry, {iter_val, slot}, "range.entry");
        const Type* entry_ty = sema_.func_sigs.at(sema_.map_funcs.at(iter_ty).entry).return_type->elem;
        unsigned field = 0;
        for (const auto& [var, type] : {std::pair(&key_vs, k_ty), std::pair(&val_vs, v_ty)}) {
            llvm::Value* addr = builder_.CreateStructGEP(struct_llvm_types_.at(entry_ty), entry, field++);
            if (var->has_value()) {
                builder_.CreateStore(builder_.CreateLoad(to_llvm_type(type), addr), get_var_addr(**var));
                sync_struct_roots(fctx, **var);
            }
        }

        fctx.loop_stack.push_back(LoopTarget{end_bb, post_bb, fctx.scopes.size()});
        emit_block(*node.body, fctx);
        if (!builder_.GetInsertBlock()->hasTerminator()) {
            builder_.CreateBr(post_bb);
        }
        fctx.loop_stack.pop_back();

        builder_.SetInsertPoint(post_bb);
        emit_safepoint_poll(fctx);
        builder_.CreateBr(cond_bb);
    }

    builder_.SetInsertPoint(end_bb);
    clear_scope_roots(fctx, fctx.scopes.back());
    fctx.scopes.pop_back();
    fctx.active_temp_slots.insert(
        fctx.active_temp_slots.end(), saved_range_temps.begin(), saved_range_temps.end());
    clear_temp_roots(fctx);
}

} // namespace baf_lang::codegen_detail
