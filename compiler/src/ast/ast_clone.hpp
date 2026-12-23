#pragma once

#include "ast/ast.hpp"

#include <memory>
#include <type_traits>
#include <vector>

namespace baf_lang {

inline std::unique_ptr<TypeExpr> clone_type_expr(const TypeExpr* t);
inline std::unique_ptr<Expr> clone_expr(const Expr* e);
inline std::unique_ptr<Stmt> clone_stmt(const Stmt* s);
inline std::unique_ptr<BlockStmt> clone_block(const BlockStmt* b);

inline std::unique_ptr<TypeExpr> clone_type_expr(const TypeExpr* t) {
    if (t == nullptr) return nullptr;
    return std::visit([&](const auto& node) -> std::unique_ptr<TypeExpr> {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, NamedTypeExpr>) {
            std::vector<std::unique_ptr<TypeExpr>> args;
            args.reserve(node.type_args.size());
            for (const auto& a : node.type_args) {
                args.push_back(clone_type_expr(a.get()));
            }
            return std::make_unique<TypeExpr>(TypeExpr{t->span, NamedTypeExpr{node.pkg_alias, node.name, std::move(args)}});
        } else if constexpr (std::is_same_v<T, PointerTypeExpr>) {
            return std::make_unique<TypeExpr>(TypeExpr{t->span, PointerTypeExpr{clone_type_expr(node.elem.get())}});
        } else if constexpr (std::is_same_v<T, SliceTypeExpr>) {
            return std::make_unique<TypeExpr>(TypeExpr{t->span, SliceTypeExpr{clone_type_expr(node.elem.get())}});
        } else if constexpr (std::is_same_v<T, ArrayTypeExpr>) {
            return std::make_unique<TypeExpr>(TypeExpr{
                t->span, ArrayTypeExpr{std::shared_ptr<Expr>(clone_expr(node.len.get())), clone_type_expr(node.elem.get())}});
        } else if constexpr (std::is_same_v<T, MapTypeExpr>) {
            return std::make_unique<TypeExpr>(
                TypeExpr{t->span, MapTypeExpr{clone_type_expr(node.key.get()), clone_type_expr(node.val.get())}});
        } else if constexpr (std::is_same_v<T, FuncTypeExpr>) {
            std::vector<std::unique_ptr<TypeExpr>> params;
            params.reserve(node.params.size());
            for (const auto& p : node.params) {
                params.push_back(clone_type_expr(p.get()));
            }
            return std::make_unique<TypeExpr>(TypeExpr{
                t->span, FuncTypeExpr{std::move(params), clone_type_expr(node.return_type.get()), node.is_variadic}});
        } else {
            std::vector<std::unique_ptr<TypeExpr>> elems;
            elems.reserve(node.elems.size());
            for (const auto& el : node.elems) {
                elems.push_back(clone_type_expr(el.get()));
            }
            return std::make_unique<TypeExpr>(TypeExpr{t->span, TupleTypeExpr{std::move(elems)}});
        }
    }, t->node);
}

inline Param clone_param(const Param& p) {
    return Param{p.span, p.name, clone_type_expr(p.type.get()), p.is_variadic};
}

inline TypeParam clone_type_param(const TypeParam& tp) {
    return TypeParam{tp.span, tp.name, clone_type_expr(tp.constraint.get())};
}

inline std::unique_ptr<Expr> clone_expr(const Expr* e) {
    if (e == nullptr) return nullptr;
    return std::visit([&](const auto& node) -> std::unique_ptr<Expr> {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, IntLitExpr>) {
            return std::make_unique<Expr>(Expr{e->span, IntLitExpr{node.value, node.is_char}});
        } else if constexpr (std::is_same_v<T, FloatLitExpr>) {
            return std::make_unique<Expr>(Expr{e->span, FloatLitExpr{node.value}});
        } else if constexpr (std::is_same_v<T, BoolLitExpr>) {
            return std::make_unique<Expr>(Expr{e->span, BoolLitExpr{node.value}});
        } else if constexpr (std::is_same_v<T, StringLitExpr>) {
            return std::make_unique<Expr>(Expr{e->span, StringLitExpr{node.value}});
        } else if constexpr (std::is_same_v<T, NilExpr>) {
            return std::make_unique<Expr>(Expr{e->span, NilExpr{}});
        } else if constexpr (std::is_same_v<T, IdentExpr>) {
            return std::make_unique<Expr>(Expr{e->span, IdentExpr{node.name}});
        } else if constexpr (std::is_same_v<T, UnaryExpr>) {
            return std::make_unique<Expr>(Expr{e->span, UnaryExpr{node.op, clone_expr(node.operand.get())}});
        } else if constexpr (std::is_same_v<T, BinaryExpr>) {
            return std::make_unique<Expr>(
                Expr{e->span, BinaryExpr{node.op, clone_expr(node.lhs.get()), clone_expr(node.rhs.get())}});
        } else if constexpr (std::is_same_v<T, CallExpr>) {
            std::vector<std::unique_ptr<Expr>> args;
            args.reserve(node.args.size());
            for (const auto& a : node.args) {
                // Undo sema's packing of variadic arguments, which the clone is checked again for.
                if (node.packed && &a == &node.args.back()) {
                    if (const auto* pack = std::get_if<SliceLitExpr>(&a->node)) {
                        for (const auto& el : pack->elems) {
                            args.push_back(clone_expr(el.get()));
                        }
                    }
                    continue;
                }
                args.push_back(clone_expr(a.get()));
            }
            CallExpr call{clone_expr(node.callee.get()), std::move(args)};
            call.spread = node.spread;
            return std::make_unique<Expr>(Expr{e->span, std::move(call)});
        } else if constexpr (std::is_same_v<T, FieldExpr>) {
            return std::make_unique<Expr>(Expr{e->span, FieldExpr{clone_expr(node.base.get()), node.field}});
        } else if constexpr (std::is_same_v<T, StructLitExpr>) {
            std::vector<std::unique_ptr<TypeExpr>> type_args;
            type_args.reserve(node.type_args.size());
            for (const auto& ta : node.type_args) {
                type_args.push_back(clone_type_expr(ta.get()));
            }
            std::vector<StructLitField> fields;
            fields.reserve(node.fields.size());
            for (const auto& f : node.fields) {
                fields.push_back(StructLitField{f.span, f.name, clone_expr(f.value.get())});
            }
            return std::make_unique<Expr>(
                Expr{e->span, StructLitExpr{node.pkg_alias, node.type_name, std::move(type_args), std::move(fields)}});
        } else if constexpr (std::is_same_v<T, SliceLitExpr>) {
            std::vector<std::unique_ptr<Expr>> elems;
            elems.reserve(node.elems.size());
            for (const auto& el : node.elems) {
                elems.push_back(clone_expr(el.get()));
            }
            return std::make_unique<Expr>(
                Expr{e->span, SliceLitExpr{clone_type_expr(node.elem_type.get()), std::move(elems)}});
        } else if constexpr (std::is_same_v<T, ArrayLitExpr>) {
            std::vector<std::unique_ptr<Expr>> elems;
            elems.reserve(node.elems.size());
            for (const auto& el : node.elems) {
                elems.push_back(clone_expr(el.get()));
            }
            return std::make_unique<Expr>(
                Expr{e->span, ArrayLitExpr{clone_type_expr(node.type.get()), std::move(elems)}});
        } else if constexpr (std::is_same_v<T, SliceConvExpr>) {
            return std::make_unique<Expr>(
                Expr{e->span, SliceConvExpr{clone_type_expr(node.elem_type.get()), clone_expr(node.arg.get())}});
        } else if constexpr (std::is_same_v<T, MapLitExpr>) {
            std::vector<MapLitEntry> entries;
            entries.reserve(node.entries.size());
            for (const auto& en : node.entries) {
                entries.push_back(MapLitEntry{en.span, clone_expr(en.key.get()), clone_expr(en.val.get())});
            }
            return std::make_unique<Expr>(Expr{
                e->span,
                MapLitExpr{clone_type_expr(node.key_type.get()), clone_type_expr(node.val_type.get()), std::move(entries)},
            });
        } else if constexpr (std::is_same_v<T, NewExpr>) {
            return std::make_unique<Expr>(Expr{e->span, NewExpr{clone_type_expr(node.type.get())}});
        } else if constexpr (std::is_same_v<T, MakeExpr>) {
            std::vector<std::unique_ptr<Expr>> args;
            args.reserve(node.args.size());
            for (const auto& a : node.args) {
                args.push_back(clone_expr(a.get()));
            }
            return std::make_unique<Expr>(
                Expr{e->span, MakeExpr{clone_type_expr(node.type.get()), std::move(args)}});
        } else if constexpr (std::is_same_v<T, IndexExpr>) {
            return std::make_unique<Expr>(
                Expr{e->span, IndexExpr{clone_expr(node.base.get()), clone_expr(node.index.get())}});
        } else if constexpr (std::is_same_v<T, SliceExpr>) {
            return std::make_unique<Expr>(Expr{
                e->span,
                SliceExpr{clone_expr(node.base.get()), clone_expr(node.low.get()), clone_expr(node.high.get())},
            });
        } else if constexpr (std::is_same_v<T, FuncLitExpr>) {
            std::vector<Param> params;
            params.reserve(node.params.size());
            for (const auto& p : node.params) {
                params.push_back(clone_param(p));
            }
            return std::make_unique<Expr>(Expr{
                e->span,
                FuncLitExpr{std::move(params), clone_type_expr(node.return_type.get()),
                            clone_block(node.body.get()), clone_expr(node.body_expr.get()), node.arrow_span},
            });
        } else if constexpr (std::is_same_v<T, DotIdentExpr>) {
            return std::make_unique<Expr>(Expr{e->span, DotIdentExpr{node.name}});
        } else if constexpr (std::is_same_v<T, GenericInstExpr>) {
            std::vector<std::unique_ptr<TypeExpr>> type_args;
            type_args.reserve(node.type_args.size());
            for (const auto& ta : node.type_args) {
                type_args.push_back(clone_type_expr(ta.get()));
            }
            return std::make_unique<Expr>(
                Expr{e->span, GenericInstExpr{clone_expr(node.target.get()), std::move(type_args)}});
        } else if constexpr (std::is_same_v<T, TryExpr>) {
            return std::make_unique<Expr>(Expr{e->span, TryExpr{clone_expr(node.operand.get())}});
        } else if constexpr (std::is_same_v<T, CatchExpr>) {
            return std::make_unique<Expr>(Expr{
                e->span,
                CatchExpr{
                    clone_expr(node.lhs.get()),
                    clone_block(node.handler.get()),
                    node.err_binding,
                    node.binding_span,
                },
            });
        } else {
            return std::make_unique<Expr>(Expr{
                e->span,
                OrExpr{
                    clone_expr(node.lhs.get()),
                    clone_expr(node.fallback_expr.get()),
                    clone_block(node.fallback_block.get()),
                },
            });
        }
    }, e->node);
}

inline std::unique_ptr<BlockStmt> clone_block(const BlockStmt* b) {
    if (b == nullptr) return nullptr;
    auto blk = std::make_unique<BlockStmt>();
    blk->span = b->span;
    blk->stmts.reserve(b->stmts.size());
    for (const auto& s : b->stmts) {
        blk->stmts.push_back(clone_stmt(s.get()));
    }
    return blk;
}

inline SwitchCase clone_switch_case(const SwitchCase& c) {
    std::vector<std::unique_ptr<Expr>> exprs;
    exprs.reserve(c.exprs.size());
    for (const auto& ce : c.exprs) exprs.push_back(clone_expr(ce.get()));
    std::vector<std::unique_ptr<Stmt>> body;
    body.reserve(c.body.size());
    for (const auto& bs : c.body) body.push_back(clone_stmt(bs.get()));
    std::vector<std::unique_ptr<TypeExpr>> types;
    types.reserve(c.types.size());
    for (const auto& t : c.types) types.push_back(clone_type_expr(t.get()));
    return SwitchCase{c.span, c.is_default, std::move(exprs), std::move(body), std::move(types), c.has_nil, c.binds};
}

inline ComptimeRange clone_comptime_range(const ComptimeRange& range) {
    return ComptimeRange{range.kind, range.span, clone_type_expr(range.target_type.get()), range.field};
}

inline SwitchClauseVariant clone_switch_clause(const SwitchClauseVariant& clause) {
    return std::visit([](const auto& item) -> SwitchClauseVariant {
        using T = std::decay_t<decltype(item)>;
        if constexpr (std::is_same_v<T, SwitchCase>) {
            return clone_switch_case(item);
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ComptimeSwitchIf>>) {
            std::vector<SwitchClauseVariant> then_clauses;
            then_clauses.reserve(item->then_clauses.size());
            for (const auto& sub : item->then_clauses) then_clauses.push_back(clone_switch_clause(sub));
            std::vector<SwitchClauseVariant> else_clauses;
            else_clauses.reserve(item->else_clauses.size());
            for (const auto& sub : item->else_clauses) else_clauses.push_back(clone_switch_clause(sub));
            return std::make_unique<ComptimeSwitchIf>(ComptimeSwitchIf{
                item->span, clone_expr(item->cond.get()), std::move(then_clauses), std::move(else_clauses)});
        } else {
            std::vector<SwitchClauseVariant> body_clauses;
            body_clauses.reserve(item->body_clauses.size());
            for (const auto& sub : item->body_clauses) body_clauses.push_back(clone_switch_clause(sub));
            return std::make_unique<ComptimeSwitchFor>(ComptimeSwitchFor{
                item->span, item->var, clone_comptime_range(item->range), std::move(body_clauses)});
        }
    }, clause);
}

inline std::unique_ptr<Stmt> clone_stmt(const Stmt* s) {
    if (s == nullptr) return nullptr;
    return std::visit([&](const auto& node) -> std::unique_ptr<Stmt> {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, std::unique_ptr<BlockStmt>>) {
            return std::make_unique<Stmt>(Stmt{s->span, clone_block(node.get())});
        } else if constexpr (std::is_same_v<T, VarStmt>) {
            return std::make_unique<Stmt>(
                Stmt{s->span, VarStmt{node.name, clone_type_expr(node.type.get()), clone_expr(node.init.get()),
                                      node.name_span}});
        } else if constexpr (std::is_same_v<T, ConstStmt>) {
            return std::make_unique<Stmt>(
                Stmt{s->span, ConstStmt{node.name, clone_type_expr(node.type.get()), clone_expr(node.init.get()),
                                        node.name_span}});
        } else if constexpr (std::is_same_v<T, ShortVarStmt>) {
            return std::make_unique<Stmt>(
                Stmt{s->span, ShortVarStmt{node.name, clone_expr(node.init.get()), node.name_span}});
        } else if constexpr (std::is_same_v<T, CommaOkStmt>) {
            return std::make_unique<Stmt>(Stmt{
                s->span,
                CommaOkStmt{node.val_name, node.ok_name, node.is_short_decl,
                            clone_expr(node.map_expr.get()), clone_expr(node.key_expr.get()), node.val_span, node.ok_span},
            });
        } else if constexpr (std::is_same_v<T, MultiAssignStmt>) {
            std::vector<std::unique_ptr<Expr>> targets;
            targets.reserve(node.targets.size());
            for (const auto& tg : node.targets) targets.push_back(clone_expr(tg.get()));
            std::vector<std::unique_ptr<Expr>> values;
            values.reserve(node.values.size());
            for (const auto& v : node.values) values.push_back(clone_expr(v.get()));
            return std::make_unique<Stmt>(
                Stmt{s->span, MultiAssignStmt{node.is_short_decl, std::move(targets), std::move(values)}});
        } else if constexpr (std::is_same_v<T, AssignStmt>) {
            return std::make_unique<Stmt>(
                Stmt{s->span, AssignStmt{node.op, clone_expr(node.target.get()), clone_expr(node.value.get())}});
        } else if constexpr (std::is_same_v<T, IncDecStmt>) {
            return std::make_unique<Stmt>(Stmt{s->span, IncDecStmt{node.op, clone_expr(node.target.get())}});
        } else if constexpr (std::is_same_v<T, IfStmt>) {
            return std::make_unique<Stmt>(Stmt{
                s->span,
                IfStmt{clone_stmt(node.init.get()), clone_expr(node.cond.get()),
                       clone_block(node.then_block.get()), clone_stmt(node.else_stmt.get())},
            });
        } else if constexpr (std::is_same_v<T, ForStmt>) {
            return std::make_unique<Stmt>(Stmt{
                s->span,
                ForStmt{clone_stmt(node.init.get()), clone_expr(node.cond.get()),
                        clone_stmt(node.post.get()), clone_block(node.body.get())},
            });
        } else if constexpr (std::is_same_v<T, ForRangeStmt>) {
            return std::make_unique<Stmt>(Stmt{
                s->span,
                ForRangeStmt{node.key_name, node.val_name, clone_expr(node.iterable.get()),
                             clone_block(node.body.get()), node.has_key, node.is_try, node.key_span, node.val_span},
            });
        } else if constexpr (std::is_same_v<T, SwitchStmt>) {
            std::vector<SwitchClauseVariant> clauses;
            clauses.reserve(node.clauses.size());
            for (const auto& c : node.clauses) {
                clauses.push_back(clone_switch_clause(c));
            }
            return std::make_unique<Stmt>(
                Stmt{s->span, SwitchStmt{clone_stmt(node.init.get()), clone_expr(node.tag.get()), std::move(clauses),
                                         node.is_type_switch}});
        } else if constexpr (std::is_same_v<T, DeferStmt>) {
            return std::make_unique<Stmt>(Stmt{s->span, DeferStmt{clone_expr(node.call.get())}});
        } else if constexpr (std::is_same_v<T, ReturnStmt>) {
            std::vector<std::unique_ptr<Expr>> values;
            values.reserve(node.values.size());
            for (const auto& v : node.values) values.push_back(clone_expr(v.get()));
            return std::make_unique<Stmt>(Stmt{s->span, ReturnStmt{std::move(values)}});
        } else if constexpr (std::is_same_v<T, BreakStmt>) {
            return std::make_unique<Stmt>(Stmt{s->span, BreakStmt{}});
        } else if constexpr (std::is_same_v<T, ContinueStmt>) {
            return std::make_unique<Stmt>(Stmt{s->span, ContinueStmt{}});
        } else if constexpr (std::is_same_v<T, ComptimeIfStmt>) {
            return std::make_unique<Stmt>(Stmt{
                s->span,
                ComptimeIfStmt{clone_expr(node.cond.get()), clone_block(node.then_block.get()),
                               clone_stmt(node.else_stmt.get())},
            });
        } else if constexpr (std::is_same_v<T, ComptimeForStmt>) {
            return std::make_unique<Stmt>(Stmt{
                s->span,
                ComptimeForStmt{node.var, clone_comptime_range(node.range), clone_block(node.body.get())},
            });
        } else {
            return std::make_unique<Stmt>(Stmt{s->span, ExprStmt{clone_expr(node.expr.get())}});
        }
    }, s->node);
}

inline std::unique_ptr<FuncDecl> clone_func_decl(const FuncDecl& fn) {
    auto out = std::make_unique<FuncDecl>();
    out->span = fn.span;
    out->is_public = fn.is_public;
    out->is_extern = fn.is_extern;
    out->is_intrinsic = fn.is_intrinsic;
    out->is_exported = fn.is_exported;
    out->is_runtime = fn.is_runtime;
    out->is_attr = fn.is_attr;
    out->is_asm = fn.is_asm;
    out->library = fn.library;
    out->asm_lines = fn.asm_lines;
    if (fn.receiver.has_value()) {
        out->receiver = Receiver{fn.receiver->span, fn.receiver->name, clone_type_expr(fn.receiver->type.get()),
                                 fn.receiver->name_span};
    }
    out->name = fn.name;
    out->type_params.reserve(fn.type_params.size());
    for (const auto& tp : fn.type_params) {
        out->type_params.push_back(clone_type_param(tp));
    }
    out->params.reserve(fn.params.size());
    for (const auto& p : fn.params) {
        out->params.push_back(clone_param(p));
    }
    out->return_type = clone_type_expr(fn.return_type.get());
    out->body = clone_block(fn.body.get());
    out->attrs.reserve(fn.attrs.size());
    for (const auto& attr : fn.attrs) {
        out->attrs.push_back(AttrSpec{attr.span, clone_expr(attr.value.get())});
    }
    return out;
}

} // namespace baf_lang
