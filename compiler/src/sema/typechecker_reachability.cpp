#include "sema/typechecker_internal.hpp"

#include <algorithm>
#include <format>
#include <map>
#include <type_traits>
#include <unordered_set>
#include <variant>
#include <vector>

namespace baf_lang {

namespace {

// Finds whether code that can run starts a task: only then does a program need
// the task runtime, which costs every function a GC frame and every system
// call a hand-off. Importing a package that can spawn, such as task, does not
// by itself make a program pay for it.
//
// The walk starts at main, the tests and benchmarks, global initializers,
// exported functions and std/runtime, which codegen calls implicitly. From a
// function it follows resolved calls, function values and bound methods. A
// call through an interface may reach any method of that name. A value
// converted to an interface may have any of its methods called, including by
// codegen and the runtime, which call methods such as error() through itabs.
class SpawnReachability {
public:
    explicit SpawnReachability(const SemaResult& res) : res_(res) {}

    bool run(const std::vector<const File*>& files) {
        for (const File* file : files) {
            for (const auto& decl : file->decls) {
                if (const auto* fn = std::get_if<FuncDecl>(&decl.node); fn && fn->receiver && fn->type_params.empty()) {
                    methods_by_name_[fn->name].push_back(fn);
                }
            }
        }
        for (const auto& mono : res_.mono_funcs) {
            if (mono.decl->receiver) {
                methods_by_name_[mono.decl->name].push_back(mono.decl.get());
            }
        }

        if (res_.entry_main != nullptr) {
            reach(res_.entry_main);
        }
        for (const auto& test : res_.test_funcs) {
            reach(test.func);
        }
        reach(res_.benchmark_runner);
        for (const FuncDecl* bench : res_.benchmark_funcs) {
            reach(bench);
        }
        for (size_t i = 0; i < files.size(); ++i) {
            const bool runtime_pkg = file_is_runtime_[i];
            for (const auto& decl : files[i]->decls) {
                if (const auto* var = std::get_if<VarDecl>(&decl.node); var && var->init) {
                    expr(var->init.get());
                } else if (const auto* fn = std::get_if<FuncDecl>(&decl.node)) {
                    if (fn->is_exported || (runtime_pkg && fn->type_params.empty())) {
                        reach(fn);
                    }
                }
            }
        }

        while (!worklist_.empty()) {
            const FuncDecl* fn = worklist_.back();
            worklist_.pop_back();
            if (!fn->library.empty()) {
                libraries_.emplace(fn->library, fn);
            }
            if (fn->body) {
                block(fn->body.get());
            }
        }
        return found_;
    }

    std::vector<bool> file_is_runtime_;
    // Each library that the program calls, with one function that comes from it.
    std::map<std::string, const FuncDecl*> libraries_;

private:
    void reach(const FuncDecl* fn) {
        if (fn != nullptr && seen_.insert(fn).second) {
            worklist_.push_back(fn);
        }
    }

    // A constant can hold functions, such as the lambdas of an attribute.
    void constant(const ConstVal& value) {
        reach(value.func);
        for (const ConstVal& field : value.struct_fields) {
            constant(field);
        }
        if (value.payload != nullptr) {
            constant(*value.payload);
        }
        if (value.type != nullptr && (value.type->is_interface() || value.type->is_any())) {
            if (value.object != nullptr) {
                methods_of(value.object->init.type);
            } else if (!value.struct_fields.empty()) {
                methods_of(value.struct_fields[0].type);
            }
        }
        if (value.object != nullptr && seen_objects_.insert(value.object.get()).second) {
            constant(value.object->init);
        }
    }

    void methods_of(const Type* ty) {
        if (ty == nullptr) {
            return;
        }
        if (ty->is_pointer()) {
            ty = ty->elem;
        }
        if (ty != nullptr && ty->struct_info != nullptr && seen_types_.insert(ty).second) {
            for (const auto& [name, fn] : ty->struct_info->methods) {
                reach(fn);
            }
        }
        if (ty != nullptr && ty->is_tuple()) {
            for (const Type* elem : ty->tuple_elems) {
                methods_of(elem);
            }
        }
    }

    void methods_named(const std::string& name) {
        if (!seen_names_.insert(name).second) {
            return;
        }
        if (auto it = methods_by_name_.find(name); it != methods_by_name_.end()) {
            for (const FuncDecl* fn : it->second) {
                reach(fn);
            }
        }
    }

    void coerced(const Expr* e) {
        if (auto it = res_.expr_types.find(e); it != res_.expr_types.end()) {
            methods_of(it->second);
        }
    }

    void expr(const Expr* e) {
        if (e == nullptr) {
            return;
        }
        if (auto it = res_.func_values.find(e); it != res_.func_values.end()) {
            reach(it->second);
        }
        if (auto it = res_.comptime_expr_values.find(e); it != res_.comptime_expr_values.end()) {
            constant(it->second);
        }
        if (res_.iface_coercions.contains(e) || res_.any_tuple_coercions.contains(e)) {
            coerced(e);
        }
        std::visit([&](const auto& node) { expr_node(node); }, e->node);
    }

    void expr_node(const CallExpr& call) {
        if (auto it = res_.calls.find(&call); it != res_.calls.end()) {
            const ResolvedCall& rc = it->second;
            if (rc.kind == ResolvedCall::Kind::IntrinsicTaskStart) {
                found_ = true;
            }
            reach(rc.func);
            if (rc.kind == ResolvedCall::Kind::InterfaceCall && rc.iface_type != nullptr) {
                const InterfaceInfo* info = rc.iface_type->interface_info;
                if (info != nullptr && rc.iface_method_index < info->methods.size()) {
                    methods_named(info->methods[rc.iface_method_index].name);
                }
            }
        }
        expr(call.callee.get());
        for (const auto& arg : call.args) {
            expr(arg.get());
        }
    }

    void expr_node(const FieldExpr& field) {
        if (auto it = res_.bound_methods.find(&field); it != res_.bound_methods.end()) {
            reach(it->second.func);
        }
        expr(field.base.get());
    }

    void expr_node(const UnaryExpr& n) { expr(n.operand.get()); }
    void expr_node(const BinaryExpr& n) {
        expr(n.lhs.get());
        expr(n.rhs.get());
    }
    void expr_node(const StructLitExpr& n) {
        for (const auto& f : n.fields) {
            expr(f.value.get());
        }
    }
    void expr_node(const SliceLitExpr& n) {
        for (const auto& el : n.elems) {
            expr(el.get());
        }
    }
    void expr_node(const ArrayLitExpr& n) {
        for (const auto& el : n.elems) {
            expr(el.get());
        }
    }
    void expr_node(const SliceConvExpr& n) { expr(n.arg.get()); }
    void expr_node(const MapLitExpr& n) {
        for (const auto& entry : n.entries) {
            expr(entry.key.get());
            expr(entry.val.get());
        }
    }
    void expr_node(const MakeExpr& n) {
        for (const auto& arg : n.args) {
            expr(arg.get());
        }
    }
    void expr_node(const IndexExpr& n) {
        expr(n.base.get());
        expr(n.index.get());
    }
    void expr_node(const SliceExpr& n) {
        expr(n.base.get());
        expr(n.low.get());
        expr(n.high.get());
    }
    void expr_node(const FuncLitExpr& n) {
        if (n.body) {
            block(n.body.get());
        }
        expr(n.body_expr.get());
    }
    void expr_node(const GenericInstExpr& n) { expr(n.target.get()); }
    void expr_node(const TryExpr& n) { expr(n.operand.get()); }
    void expr_node(const CatchExpr& n) {
        expr(n.lhs.get());
        if (n.handler) {
            block(n.handler.get());
        }
    }
    void expr_node(const OrExpr& n) {
        expr(n.lhs.get());
        expr(n.fallback_expr.get());
        if (n.fallback_block) {
            block(n.fallback_block.get());
        }
    }
    // Literals, identifiers, nil, `.variant` and new(T) hold no code.
    template <typename T>
    void expr_node(const T&) {}

    void block(const BlockStmt* b) {
        if (b == nullptr) {
            return;
        }
        for (const auto& s : b->stmts) {
            stmt(s.get());
        }
    }

    void stmt(const Stmt* s) {
        if (s == nullptr) {
            return;
        }
        std::visit([&](const auto& node) { stmt_node(*s, node); }, s->node);
    }

    void stmt_node(const Stmt&, const std::unique_ptr<BlockStmt>& b) { block(b.get()); }
    void stmt_node(const Stmt&, const VarStmt& n) { expr(n.init.get()); }
    void stmt_node(const Stmt&, const ConstStmt& n) { expr(n.init.get()); }
    void stmt_node(const Stmt&, const ShortVarStmt& n) { expr(n.init.get()); }
    void stmt_node(const Stmt&, const CommaOkStmt& n) {
        expr(n.map_expr.get());
        expr(n.key_expr.get());
    }
    void stmt_node(const Stmt&, const MultiAssignStmt& n) {
        for (const auto& t : n.targets) {
            expr(t.get());
        }
        for (const auto& v : n.values) {
            expr(v.get());
        }
    }
    void stmt_node(const Stmt&, const AssignStmt& n) {
        expr(n.target.get());
        expr(n.value.get());
    }
    void stmt_node(const Stmt&, const IncDecStmt& n) { expr(n.target.get()); }
    void stmt_node(const Stmt&, const IfStmt& n) {
        stmt(n.init.get());
        expr(n.cond.get());
        block(n.then_block.get());
        stmt(n.else_stmt.get());
    }
    void stmt_node(const Stmt&, const ForStmt& n) {
        stmt(n.init.get());
        expr(n.cond.get());
        stmt(n.post.get());
        block(n.body.get());
    }
    void stmt_node(const Stmt&, const ForRangeStmt& n) {
        expr(n.iterable.get());
        block(n.body.get());
    }
    void stmt_node(const Stmt& s, const SwitchStmt& n) {
        stmt(n.init.get());
        expr(n.tag.get());
        clauses(n.clauses);
        // Comptime clauses are resolved into cases that codegen emits instead.
        if (auto it = res_.resolved_switch_cases.find(&s); it != res_.resolved_switch_cases.end()) {
            for (const SwitchCase* c : it->second.cases) {
                switch_case(*c);
            }
        }
    }
    void stmt_node(const Stmt&, const DeferStmt& n) { expr(n.call.get()); }
    void stmt_node(const Stmt&, const ReturnStmt& n) {
        for (const auto& v : n.values) {
            expr(v.get());
        }
    }
    void stmt_node(const Stmt&, const ComptimeIfStmt& n) {
        block(n.then_block.get());
        stmt(n.else_stmt.get());
    }
    void stmt_node(const Stmt& s, const ComptimeForStmt& n) {
        block(n.body.get());
        // Codegen emits the unrolled copies, which sema checked.
        if (auto it = res_.comptime_unrolled_blocks.find(&s); it != res_.comptime_unrolled_blocks.end()) {
            for (const auto& copy : it->second) {
                block(copy.get());
            }
        }
    }
    void stmt_node(const Stmt&, const ExprStmt& n) { expr(n.expr.get()); }
    void stmt_node(const Stmt&, const BreakStmt&) {}
    void stmt_node(const Stmt&, const ContinueStmt&) {}

    void switch_case(const SwitchCase& c) {
        for (const auto& e : c.exprs) {
            expr(e.get());
        }
        for (const auto& s : c.body) {
            stmt(s.get());
        }
    }

    void clauses(const std::vector<SwitchClauseVariant>& list) {
        for (const auto& clause : list) {
            if (const auto* c = std::get_if<SwitchCase>(&clause)) {
                switch_case(*c);
            } else if (const auto* ci = std::get_if<std::unique_ptr<ComptimeSwitchIf>>(&clause)) {
                clauses((*ci)->then_clauses);
                clauses((*ci)->else_clauses);
            } else if (const auto* cf = std::get_if<std::unique_ptr<ComptimeSwitchFor>>(&clause)) {
                clauses((*cf)->body_clauses);
            }
        }
    }

    const SemaResult& res_;
    std::unordered_map<std::string, std::vector<const FuncDecl*>> methods_by_name_;
    std::unordered_set<const FuncDecl*> seen_;
    std::unordered_set<const Type*> seen_types_;
    std::unordered_set<const StaticObject*> seen_objects_;
    std::unordered_set<std::string> seen_names_;
    std::vector<const FuncDecl*> worklist_;
    bool found_ = false;
};

} // namespace

void restrict_spawn_to_reachable(SemaResult& res, DiagnosticEngine& diag, const std::vector<const File*>& files,
                                 const std::vector<bool>& file_is_runtime) {
    const auto has_library = [](const Decl& decl) {
        const auto* fn = std::get_if<FuncDecl>(&decl.node);
        return fn != nullptr && !fn->library.empty();
    };
    if (!res.uses_spawn &&
        std::ranges::none_of(files, [&](const File* file) { return std::ranges::any_of(file->decls, has_library); })) {
        return;
    }
    SpawnReachability walk(res);
    walk.file_is_runtime_ = file_is_runtime;
    res.uses_spawn = walk.run(files);
    for (const auto& [library, fn] : walk.libraries_) {
        res.libraries.push_back(library);
        if (res.uses_spawn && library == walk.libraries_.begin()->first) {
            DiagnosticEngine::FileScope scope(diag, res.func_sigs.at(fn).source_file);
            diag.report_error(fn->span, std::format("program starts tasks and calls '{}' from library '{}'; tasks run "
                                                    "on threads that C libraries do not support", fn->name, library));
        }
    }
}

} // namespace baf_lang
