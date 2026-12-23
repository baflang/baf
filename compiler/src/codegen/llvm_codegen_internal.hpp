#pragma once

#include "codegen/llvm_codegen.hpp"

#include <llvm/IR/DIBuilder.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Module.h>

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace llvm {
class TargetMachine;
}

namespace baf_lang::codegen_detail {

struct PackageView {
    size_t id = 0;
    std::vector<const File*> files;
};

class CodegenImpl {
public:
    CodegenImpl(std::vector<PackageView> packages, EntryMode entry_mode,
                const SemaResult& sema, BuildProfile profile,
                DiagnosticEngine& diag, std::string_view module_name, bool report_escapes,
                std::string_view target_cpu = "generic", int test_results_fd = -1);
    ~CodegenImpl();

    bool compile(bool link_runtime = false, bool escapes_only = false);
    // The [gc] table of baf.toml, passed to the runtime at startup.
    void set_gc_settings(const GcSettings& settings) { gc_settings_ = settings; }
    std::string dump_ir() const;
    // runtime_path is only written in debug builds.
    void split_preserving_functions(llvm::Module& mod);
    bool write_object(const std::string& path);
    // How the functions and variables of std/runtime that are not generic are compiled.
    enum class RuntimeCode {
        Whole,    // With the program, which is the runtime itself or its tests.
        Separate, // Not at all: the program links them from the prebuilt runtime.
        Unit,     // Into the prebuilt runtime.
    };
    void set_runtime_code(RuntimeCode code) { runtime_code_ = code; }
    // The prebuilt runtime's small functions as bitcode, for an optimized program to inline.
    void set_runtime_bitcode(std::string_view bitcode) { runtime_bitcode_ = bitcode; }
    bool write_runtime_bitcode(const std::string& path);

private:
    struct VarStorage {
        const Type* type = nullptr;
        llvm::Value* ptr = nullptr;
        bool is_gc_ptr_slot = false;
        bool is_escaped_box = false;
        uint64_t struct_root_base = 0;
        uint64_t struct_root_count = 0;
        bool is_capture = false;
    };

    struct LoopTarget {
        llvm::BasicBlock* break_bb = nullptr;
        llvm::BasicBlock* continue_bb = nullptr;
        size_t scope_depth = 0;
    };

    struct TempRootRange {
        uint64_t base = 0;
        uint64_t count = 0;
    };

    struct LocalRoots {
        llvm::Value* address;
        size_t first_slot;
        size_t count;
    };

    struct GcFrame {
        llvm::AllocaInst* storage = nullptr;
        llvm::StoreInst* prev = nullptr;
        llvm::StoreInst* count = nullptr;
        llvm::StoreInst* init = nullptr;
        llvm::StoreInst* push = nullptr;
        std::vector<llvm::StoreInst*> pops;
        std::vector<llvm::GetElementPtrInst*> slots;
        std::vector<LocalRoots> locals;
        // Promoted objects that contain references. Each one is placed in the
        // frame's root array so the collector scans its words while the frame
        // is live.
        std::vector<llvm::AllocaInst*> root_objects;
    };

    struct StackCandidate {
        llvm::CallInst* allocation;
        llvm::Type* type;
        bool has_refs = false;
        SourceSpan span;
        std::string_view file;
        std::string description;
    };

    struct FuncCtx {
        size_t pkg_id = 0;
        // For a `switch type` case binding an interface it found by lookup, the method table found.
        std::unordered_map<const Stmt*, llvm::Value*> type_switch_itabs;
        llvm::Function* fn = nullptr;
        const FuncDecl* decl = nullptr; // null for closures
        const Type* return_type = nullptr;
        uint64_t root_count = 0;
        uint64_t var_root_count = 0;
        uint64_t temp_root_count = 0;
        uint64_t temp_root_cursor = 0;
        bool root_variables = false; // whether temporaries read from variables need roots
        llvm::AllocaInst* gc_frame = nullptr;
        llvm::Value* gc_top_slot = nullptr;
        llvm::ArrayType* roots_arr_ty = nullptr;

        [[nodiscard]] bool is_runtime() const noexcept { return decl != nullptr && decl->is_runtime; }

        uint64_t next_slot = 0;
        bool has_defers = false;
        bool has_delayed_calls = false;
        llvm::Value* call_env_root = nullptr;
        llvm::Value* defer_head_ptr = nullptr;
        llvm::BasicBlock* defer_exit_bb = nullptr;
        std::optional<VarStorage> ret_storage;
        std::unordered_map<const Expr*, TempRootRange> temp_root_slots;
        std::unordered_map<const Expr*, uint64_t> iface_temp_root_slots;
        std::unordered_map<const Expr*, uint64_t> any_tuple_root_slots;
        std::vector<uint64_t> active_temp_slots;
        std::vector<std::unordered_map<std::string, VarStorage>> scopes;
        std::unordered_map<const void*, VarStorage> decl_storage;
        std::vector<LoopTarget> loop_stack;

        // Source locations. cur_span is the innermost expression or statement being emitted,
        // which the checks the compiler inserts report.
        SourceSpan cur_span;
        std::string loc_function;          // the function name that locations in this code show
        llvm::Value* caller_loc = nullptr; // the hidden location argument of a tracked function

        // Debug info: the innermost scope (the function or a block) and the file of this code.
        // Null when the function has no debug info.
        llvm::DIScope* di_scope = nullptr;
        llvm::DIFile* di_file = nullptr;
        llvm::DIBuilder* di_builder = nullptr;
        llvm::Value* env_slot = nullptr; // a closure's frame slot holding its environment
        SourceLoc end_loc;               // the end of the function, where deferred calls run
        uint32_t closure_count = 0; // names closures "outer.func1", "outer.func2", ...
        // Push-iterator yield closure state (null outside a synthesized yield body).
        llvm::Value* iter_state_ptr = nullptr;
        llvm::Value* iter_ret_flag_ptr = nullptr;
        llvm::Value* iter_ret_box_ptr = nullptr;
        llvm::Value* iter_defer_head_ptr = nullptr;
        std::unordered_map<const Stmt*, uint64_t> push_iter_env_slots;
    };

    // Makes span the current source position while an expression or statement
    // is emitted, for location constants and for debug line info.
    class SpanScope {
    public:
        SpanScope(CodegenImpl& cg, FuncCtx& fctx, SourceSpan span)
            : cg_(cg), fctx_(fctx), saved_(fctx.cur_span), saved_loc_(cg.builder_.getCurrentDebugLocation()) {
            fctx.cur_span = span;
            cg.set_debug_location(fctx, span);
        }
        ~SpanScope() {
            fctx_.cur_span = saved_;
            cg_.builder_.SetCurrentDebugLocation(saved_loc_);
        }
        SpanScope(const SpanScope&) = delete;
        SpanScope& operator=(const SpanScope&) = delete;

    private:
        CodegenImpl& cg_;
        FuncCtx& fctx_;
        SourceSpan saved_;
        llvm::DebugLoc saved_loc_;
    };

    // Debug info (llvm_debug_info.cpp). Debug builds describe functions, types and
    // local variables; optimized builds only line tables, which panic stack traces need.
    struct DebugUnit {
        std::unique_ptr<llvm::DIBuilder> builder;
        llvm::DICompileUnit* unit = nullptr;
    };
    [[nodiscard]] bool full_debug_info() const noexcept { return profile_ == BuildProfile::Debug; }
    void init_debug_info();
    DebugUnit& debug_unit(std::string_view file);
    llvm::DIFile* debug_file(std::string_view file);
    llvm::DIType* debug_type(const Type* ty);
    // Gives fn a subprogram and makes fctx emit line info into it.
    void begin_debug_function(FuncCtx& fctx, llvm::Function* fn, std::string_view file,
                              const std::string& name, SourceLoc at, const FuncSig* sig);
    void set_debug_location(const FuncCtx& fctx, SourceSpan span);
    // Opens a lexical block for blk; returns the scope to restore afterwards.
    llvm::DIScope* begin_debug_block(FuncCtx& fctx, SourceSpan span);
    // Describes a local variable or parameter (arg_no > 0) stored in vs.
    void declare_debug_variable(FuncCtx& fctx, const std::string& name, const VarStorage& vs, SourceSpan span,
                                unsigned arg_no);
    // Describes the variable a closure captured as field index of its environment.
    void declare_debug_capture(FuncCtx& fctx, const std::string& name, const Type* ty, unsigned index,
                               SourceSpan span);
    // Finalizes the compile units and repairs locations that later passes left out or moved.
    void finish_debug_info();

    bool link_embedded_runtime();
    bool link_runtime_bitcode();
    void share_runtime_symbols();
    bool is_shared_runtime(size_t pkg_id, const FuncDecl& fn) const;

    void init_builtin_types();
    void declare_runtime_functions();
    void declare_struct_types();
    llvm::Type* to_llvm_type(const Type* ty) const;
    llvm::Constant* create_global_string(std::string_view text, const llvm::Twine& name);
    std::string mangle_func_name(size_t pkg_id, const FuncDecl& fn) const;
    void declare_globals();
    llvm::Constant* emit_global_init(const Expr* e, const Type* ty);
    llvm::Constant* emit_layout_query(const ResolvedCall& rc) const;
    // loc is the location a tracked function receives through the wrapper; null for its declaration.
    llvm::Function* get_or_create_fn_wrapper(const FuncDecl* fn, llvm::Constant* loc = nullptr);
    // A constant source.Location for a position in a file, shared by equal positions.
    llvm::Constant* location_constant(std::string_view file, std::string_view function, SourceLoc at);
    // The location of a position in the function being emitted.
    llvm::Constant* site_location(const FuncCtx& fctx, SourceSpan span);
    // The location a call at span passes on: a tracked function passes on its own caller's.
    llvm::Value* call_location(const FuncCtx& fctx, SourceSpan span);
    // The location of a function's declaration.
    llvm::Constant* decl_location(const FuncDecl* fn);
    // The name a location shows for a function: "name" or "Type.method".
    std::string location_function_name(const FuncDecl* fn) const;
    // Appends the hidden location argument of a call to fn, if fn is tracked.
    void append_location_arg(const FuncDecl* fn, std::vector<llvm::Value*>& args, llvm::Value* loc);
    llvm::Function* get_llvm_func(const FuncDecl* fn);

    // The variable for an object that an attribute points to.
    llvm::GlobalVariable* static_object(const StaticObject& object);
    // Fills the maps that static_object made since the last call. Returns whether there were any.
    bool emit_static_maps();
    // Tells the collector about all static data that was emitted.
    void emit_static_roots();
    // The address that a constant pointer or slice refers to.
    llvm::Constant* static_address(const ConstVal& value);
    // Moves a constant payload to the slots of an enum value, as emit_enum_construct does.
    void set_payload_slots(const ConstVal& payload, const EnumInfo& info, std::vector<llvm::Constant*>& slots);
    void collect_ptr_offsets(const Type* ty, uint64_t base_offset, std::vector<uint64_t>& out);
    size_t count_gc_ptrs_in_type(const Type* ty);
    llvm::Constant* create_type_desc_from_offsets(std::string_view label, uint64_t size,
                                                  const std::vector<uint64_t>& offsets);
    llvm::Constant* get_defer_node_desc();
    llvm::Constant* get_or_create_eq_fn(const Type* ty);
    llvm::Constant* get_or_create_type_desc(const Type* ty);
    // The descriptors baf_rt_printf_any recognizes, in its order.
    llvm::GlobalVariable* fmt_any_descs();
    llvm::Constant* get_or_create_itable(const Type* src_ty, const Type* iface_ty);
    llvm::Value* emit_box_interface(llvm::Value* val, const Type* src_ty, const Type* dst_iface,
                                    FuncCtx& fctx, SourceSpan span);
    // Converts an interface value to another interface or to any. The result
    // holds the same dynamic type and data, so nothing is allocated.
    llvm::Value* emit_convert_interface(llvm::Value* val, const Type* src_ty, const Type* dst_ty);
    // The descriptor of the dynamic type of an interface or any value, or null if it is nil.
    llvm::Value* emit_dynamic_type_desc(llvm::Value* val, const Type* ty);
    // The method table that the type described by desc has for iface, or null
    // if desc is null or the type does not implement iface. Private methods
    // count only for a check made in their own package, pkg_id, unless pkg_id
    // is any_package_id.
    llvm::Value* emit_find_itab(llvm::Value* desc, const Type* iface, size_t pkg_id);
    // The address that identifies (iface, pkg_id) in type descriptor itab lists.
    llvm::Constant* get_or_create_iface_key(const Type* iface, size_t pkg_id);
    void note_boxed_type(const Type* ty);
    // Builds the itabs of every boxed type for every runtime conversion target,
    // and reports whether that added functions to emit.
    bool add_runtime_itabs();
    // Stores each boxed type's itab list in its descriptor.
    void finish_runtime_itabs();
    llvm::Value* emit_string_concat(llvm::Value* lhs, llvm::Value* rhs, FuncCtx& fctx);

    void scan_expr_may_gc(const Expr* e, bool& direct_gc, std::vector<const FuncDecl*>& fn_callees);
    void scan_stmt_may_gc(const Stmt* s, bool& direct_gc, std::vector<const FuncDecl*>& fn_callees);
    bool is_map_element(const Expr& target) const;
    bool can_be_overwritten(const Expr* e) const;
    void count_roots_in_target(const Expr* target, FuncCtx& fctx);
    bool block_may_gc(const BlockStmt& blk);
    bool expr_may_gc(const Expr& e);
    void compute_may_gc_funcs();
    void align_packed_accesses();
    void match_calling_conventions();
    // Moves large array values through memory instead of SSA registers.
    void lower_large_values();
    void optimize_module(llvm::Module& mod, llvm::TargetMachine& tm);
    void optimize_gc_storage();
    void report_heap_escape(std::string_view file, SourceSpan span, std::string_view description,
                            std::string_view reason);

    // Marks a bulk move or clear whose destination holds references.
    static constexpr const char* kMovesReferences = "baf.refs";
    void insert_write_barriers();
    void sink_gc_frame_push(llvm::Function* fn, GcFrame& frame,
                            const std::unordered_map<llvm::BasicBlock*, llvm::Instruction*>& last_call,
                            const llvm::SmallPtrSet<llvm::BasicBlock*, 32>& can_collect);
    uint64_t count_var_roots(const void* decl_node, const Type* ty);
    void add_temp_root_range(FuncCtx& fctx, const Expr* e, const Type* ty);
    void count_roots_in_expr(const Expr* e, FuncCtx& fctx, bool need_self_root = true);
    void prescan_expr_var_roots(const Expr* e, FuncCtx& fctx);
    void prescan_stmt(const Stmt* s, FuncCtx& fctx);

    llvm::Value* get_root_slot_ptr(FuncCtx& fctx, uint64_t slot);
    void store_temp_roots_rec(FuncCtx& fctx, llvm::Value* val, const Type* ty, uint64_t& slot);
    void record_temp_root(FuncCtx& fctx, const Expr* e, const Type* ty, llvm::Value* val);
    void sync_struct_roots(FuncCtx& fctx, const VarStorage& vs);
    llvm::AllocaInst* create_entry_alloca(FuncCtx& fctx, llvm::Type* ty, const std::string& name);
    llvm::AllocaInst* create_fn_entry_alloca(llvm::Function* fn, llvm::Type* ty, const std::string& name);
    // Lets a loop pause for the collector. Emits nothing in programs without tasks or in runtime-mode functions.
    void emit_safepoint_poll(const FuncCtx& fctx);
    llvm::Value* emit_gc_alloc_size(FuncCtx& fctx, uint64_t sz, llvm::Constant* desc,
                                    const std::string& name);
    llvm::Value* emit_gc_alloc_inline(FuncCtx& fctx, const Type* elem_ty, llvm::Constant* desc,
                                      const std::string& name);
    llvm::Value* emit_local_gc_alloc(FuncCtx& fctx, const Type* elem_ty, const std::string& name,
                                    SourceSpan span, std::string description);
    // A user variable (decl_node non-null) also gets debug info; arg_no > 0 marks a parameter.
    VarStorage alloc_local_var(FuncCtx& fctx, const std::string& name, const Type* ty,
                               const void* decl_node, SourceSpan span = {}, unsigned arg_no = 0);
    VarStorage alloc_local_storage(FuncCtx& fctx, const std::string& name, const Type* ty,
                                   const void* decl_node, SourceSpan span);
    llvm::Value* get_var_addr(const VarStorage& vs);
    const VarStorage* lookup_storage(FuncCtx& fctx, const std::string& name) const;
    void emit_pop_frame_if_needed(FuncCtx& fctx);
    void clear_temp_roots(FuncCtx& fctx);
    void clear_scope_roots(FuncCtx& fctx, const std::unordered_map<std::string, VarStorage>& scope);
    void setup_gc_frame_and_defers(FuncCtx& fctx, bool has_env_root);

    void emit_function(size_t pkg_id, const FuncDecl& fn);
    void emit_runtime_init(llvm::Value* init_sp);
    void emit_start_asm();
    void emit_c_main();
    void emit_asm_function(const FuncDecl& fn);
    llvm::Value* thread_word_ptr(llvm::Value* offset);
    llvm::Value* emit_simd(const FuncDecl& func, llvm::ArrayRef<llvm::Value*> args, SourceSpan span);
    void emit_start_wrapper();
    llvm::Value* emit_main(llvm::Function* entry_fn);
    llvm::Value* emit_tests();
    void emit_benchmarks();
    llvm::Value* emit_error_message(llvm::Value* itab, llvm::Value* data);
    llvm::Value* emit_bound_method(const FieldExpr& fe, const BoundMethodInfo& bm,
                                   const Expr* expr, FuncCtx& fctx);
    llvm::Value* emit_func_lit(const FuncLitExpr& lit, const Expr* expr, FuncCtx& fctx);

    void emit_block(const BlockStmt& blk, FuncCtx& fctx);
    void emit_stmt(const Stmt& stmt, FuncCtx& fctx);
    void emit_multi_assign(const Stmt& stmt, const MultiAssignStmt& node, FuncCtx& fctx);
    // Calls one of the functions in std/runtime that implement map_ty.
    llvm::Value* emit_map_call(const Type* map_ty, const FuncDecl* MapFuncs::*func, llvm::ArrayRef<llvm::Value*> args,
                               const llvm::Twine& name = "");
    // Returns the value for key, or a zero value, and whether the map contains it.
    // Emits a key that a map operation only reads (a lookup or a delete). A str(bytes)
    // conversion there shares the slice's bytes instead of copying them.
    llvm::Value* emit_map_probe_key(const Type* map_ty, const Expr* key, FuncCtx& fctx);
    std::pair<llvm::Value*, llvm::Value*> emit_map_get(FuncCtx& fctx, const Type* map_ty, llvm::Value* map,
                                                       llvm::Value* key);
    llvm::Value* emit_inc_dec(TokenKind op, const Type* ty, llvm::Value* cur);
    llvm::Value* emit_compound_op(TokenKind op, const Type* ty, llvm::Value* lhs, llvm::Value* rhs, FuncCtx& fctx);

    llvm::Value* emit_value_eq(const Type* ty, llvm::Value* lhs, llvm::Value* rhs, llvm::Function* fn);
    llvm::Value* emit_string_order(TokenKind op, llvm::Value* lhs, llvm::Value* rhs);
    static bool is_struct_lit_addr(const UnaryExpr& node) noexcept {
        return node.op == TokenKind::Amp && std::holds_alternative<StructLitExpr>(node.operand->node);
    }
    llvm::Value* emit_eq_comparison(const Type* ty, llvm::Value* lhs, llvm::Value* rhs, FuncCtx& fctx);
    void emit_switch_stmt(const Stmt& stmt, const SwitchStmt& node, FuncCtx& fctx);
    void emit_for_range(const Stmt& stmt, const ForRangeStmt& node, FuncCtx& fctx);
    void emit_error_return(llvm::Value* err_val, FuncCtx& fctx);
    void emit_push_iter_for_range(const Stmt& stmt, const ForRangeStmt& node, FuncCtx& fctx);

    void emit_defer_exit_block(FuncCtx& fctx);
    void emit_delayed_call(const Expr& expr, FuncCtx& fctx);

    llvm::Value* to_i64(llvm::Value* v, const Type* ty);
    void emit_bounds_check(FuncCtx& fctx, llvm::Value* idx, llvm::Value* len);
    void emit_slice_bounds_check(FuncCtx& fctx, llvm::Value* low, llvm::Value* high, llvm::Value* max_len);
    void emit_nil_ptr_check(FuncCtx& fctx, llvm::Value* ptr);
    llvm::Value* emit_atomic(FuncCtx& fctx, const ResolvedCall& rc, const CallExpr& call,
                             llvm::ArrayRef<llvm::Value*> args);
    llvm::Value* emit_int_div_rem(FuncCtx& fctx, TokenKind op, const Type* ty,
                                    llvm::Value* lhs, llvm::Value* rhs);
    llvm::Value* emit_int_shift(FuncCtx& fctx, TokenKind op, const Type* ty,
                                  llvm::Value* lhs, llvm::Value* rhs);
    llvm::Value* emit_lvalue(const Expr* e, FuncCtx& fctx, const VarStorage** out_root_sync = nullptr);
    bool is_gep_lvalue_base(const Expr* b) const;
    llvm::Value* emit_array_elem_ptr(const IndexExpr& idx, FuncCtx& fctx, const VarStorage** out_root_sync = nullptr);
    bool expr_may_have_effects(const Expr* e) const;
    llvm::Constant* emit_const_val(const ConstVal& cv);
    llvm::Value* emit_expr_raw(const Expr* e, FuncCtx& fctx);
    llvm::Value* emit_expr(const Expr* e, FuncCtx& fctx);

    struct CallReceiver {
        const Expr* expr = nullptr;
        const Type* type = nullptr;
    };
    struct CallInputs {
        llvm::Value* receiver = nullptr;
        std::vector<llvm::Value*> args;
        llvm::Value* location = nullptr; // for a call that needs its location, captured where it was written
    };
    CallReceiver call_receiver(const CallExpr& call, const ResolvedCall& rc) const;
    llvm::Value* emit_call_receiver(CallReceiver receiver, const ResolvedCall& rc, FuncCtx& fctx);
    const std::vector<const Type*>& call_params(const ResolvedCall& rc, CallReceiver receiver) const;
    // `Enum.name(payload)`: the tag, then the payload's words in the enum's slots.
    llvm::Value* emit_enum_construct(const CallExpr& call, const Expr* call_expr, FuncCtx& fctx);
    // The payload of variant index of the enum value, which holds that variant.
    llvm::Value* emit_enum_payload(llvm::Value* value, const Type* enum_ty, size_t index, FuncCtx& fctx);
    llvm::Value* emit_enum_payload_fn(llvm::Value* value, const Type* enum_ty, size_t index, llvm::Function* fn);
    llvm::Value* emit_enum_name(llvm::Value* value, const Type* enum_ty, llvm::Function* fn);
    llvm::Value* emit_enum_from(llvm::Value* src, const Type* src_ty, const Type* enum_ty, llvm::Function* fn);
    llvm::Value* emit_map_key_hash(llvm::Value* key, llvm::Value* seed, const Type* key_ty, llvm::Function* fn);
    llvm::Value* emit_map_key_eq(llvm::Value* lhs, llvm::Value* rhs, const Type* key_ty, llvm::Function* fn);
    llvm::Value* emit_call(const CallExpr& call, const Expr* call_expr, FuncCtx& fctx,
                           const CallInputs* captured = nullptr);

    std::vector<PackageView> packages_;
    GcSettings gc_settings_;
    EntryMode entry_mode_;
    int test_results_fd_;
    const SemaResult& sema_;
    BuildProfile profile_;
    DiagnosticEngine& diag_;
    bool report_escapes_;
    std::string target_cpu_;
    std::map<std::tuple<std::string, uint32_t, uint32_t, std::string>, std::string_view> heap_escapes_;

    std::unique_ptr<llvm::LLVMContext> ctx_;
    std::unique_ptr<llvm::Module> mod_;
    RuntimeCode runtime_code_ = RuntimeCode::Whole;
    std::string_view runtime_bitcode_;
    llvm::IRBuilder<> builder_;
    std::unique_ptr<llvm::TargetMachine> tm_;

    llvm::PointerType* ptr_ty_ = nullptr;
    llvm::Type* i8_ty_ = nullptr;
    llvm::Type* i16_ty_ = nullptr;
    llvm::Type* i32_ty_ = nullptr;
    llvm::Type* i64_ty_ = nullptr;
    llvm::Type* f32_ty_ = nullptr;
    llvm::Type* f64_ty_ = nullptr;
    llvm::Type* bool_ty_ = nullptr;
    llvm::Type* void_ty_ = nullptr;
    llvm::StructType* baf_string_ty_ = nullptr;
    llvm::StructType* baf_slice_ty_ = nullptr;
    llvm::StructType* baf_type_desc_ty_ = nullptr;
    llvm::StructType* baf_iface_ty_ = nullptr;
    llvm::StructType* baf_fmt_arg_ty_ = nullptr;
    llvm::StructType* baf_gc_fast_ty_ = nullptr;
    llvm::StructType* baf_closure_ty_ = nullptr;
    llvm::StructType* baf_location_ty_ = nullptr; // source.Location: file, function, line, column
    llvm::StructType* baf_defer_node_ty_ = nullptr;
    llvm::Constant* defer_node_desc_ = nullptr;
    uint64_t closure_counter_ = 0;
    uint64_t wrapper_counter_ = 0;
    uint64_t delayed_call_counter_ = 0;
    uint64_t itable_counter_ = 0;
    uint64_t eq_fn_counter_ = 0;

    llvm::FunctionCallee rt_init_;
    llvm::FunctionCallee rt_shutdown_;
    llvm::FunctionCallee os_init_args_;
    llvm::FunctionCallee gc_configure_;
    llvm::FunctionCallee task_init_;
    llvm::FunctionCallee gc_register_globals_;
    llvm::FunctionCallee task_spawn_scoped_;
    llvm::FunctionCallee task_spawn_child_;
    llvm::FunctionCallee task_safepoint_;
    llvm::FunctionCallee task_drain_;
    llvm::FunctionCallee task_block_begin_;
    llvm::FunctionCallee task_block_end_;
    llvm::FunctionCallee rt_exit_;
    llvm::FunctionCallee sys_write_;
    llvm::FunctionCallee rt_memcmp_;
    llvm::FunctionCallee rt_str_switch_short_;
    llvm::FunctionCallee rt_str_switch_long_;
    llvm::FunctionCallee gc_push_frame_;
    llvm::FunctionCallee gc_pop_frame_;
    llvm::FunctionCallee gc_alloc_;
    llvm::FunctionCallee gc_alloc_slow_;
    llvm::FunctionCallee gc_top_slot_;
    llvm::GlobalVariable* gc_top_global_ = nullptr;
    llvm::GlobalVariable* gc_fast_global_ = nullptr;
    llvm::FunctionCallee slice_make_into_;
    llvm::FunctionCallee slice_append_into_;
    llvm::FunctionCallee slice_append_slice_into_;
    llvm::FunctionCallee slice_grow_into_;
    llvm::FunctionCallee str_from_bytes_into_;
    llvm::FunctionCallee bytes_from_str_into_;
    llvm::FunctionCallee str_concat_into_;
    llvm::FunctionCallee slice_copy_;
    llvm::FunctionCallee bounds_panic_;
    llvm::FunctionCallee slice_bounds_panic_;
    llvm::FunctionCallee nil_iface_panic_;
    llvm::FunctionCallee nil_ptr_panic_;
    llvm::FunctionCallee div_zero_panic_;
    llvm::FunctionCallee neg_shift_panic_;
    llvm::FunctionCallee range_iter_panic_;
    llvm::FunctionCallee rt_ptr_eq_;
    llvm::FunctionCallee rt_iface_eq_;
    llvm::FunctionCallee rt_itab_find_;
    llvm::FunctionCallee rt_test_begin_;
    llvm::FunctionCallee rt_test_end_;
    llvm::FunctionCallee rt_test_summary_;
    llvm::FunctionCallee rt_printf_;
    llvm::FunctionCallee rt_sprintf_;
    llvm::FunctionCallee rt_printf_any_;
    llvm::FunctionCallee rt_sprintf_any_;
    llvm::GlobalVariable* fmt_any_descs_ = nullptr; // see fmt_any_descs()
    llvm::FunctionCallee rt_panic_str_;
    llvm::FunctionCallee rt_panic_arg_;

    llvm::Value* pack_fmt_arg(const Type* aty, llvm::Value* aval);

    std::unordered_map<const Type*, llvm::StructType*> struct_llvm_types_;
    std::unordered_map<const Type*, llvm::Constant*> type_descs_;
    std::unordered_map<const Type*, llvm::Constant*> type_eq_fns_;
    std::map<std::pair<const Type*, const Type*>, llvm::Constant*> itables_;
    // Concrete types stored in an interface or any, and interfaces converted
    // to at run time, in the order first seen.
    std::map<std::pair<const Type*, std::string>, llvm::Function*> ithunks_;
    std::vector<const Type*> boxed_types_;
    std::unordered_set<const Type*> boxed_type_set_;
    std::vector<std::pair<const Type*, size_t>> runtime_iface_targets_;
    std::map<std::pair<const Type*, size_t>, llvm::GlobalVariable*> iface_keys_;
    // How many boxed types and targets add_runtime_itabs has paired so far.
    size_t paired_types_ = 0;
    size_t paired_targets_ = 0;
    // Each boxed type's (key, itab) pairs.
    std::unordered_map<const Type*, std::vector<std::pair<llvm::Constant*, llvm::Constant*>>> runtime_itabs_;
    llvm::GlobalVariable* null_itab_slot_ = nullptr;
    std::unordered_map<const FuncDecl*, llvm::Function*> llvm_funcs_;
    std::vector<std::pair<size_t, const FuncDecl*>> pending_funcs_;
    std::map<std::pair<const FuncDecl*, llvm::Constant*>, llvm::Function*> fn_wrappers_;
    std::map<std::tuple<std::string_view, std::string, uint32_t, uint32_t>, llvm::Constant*> locations_;
    std::unordered_map<std::string, llvm::Constant*> location_strings_;
    std::unordered_map<const FuncDecl*, llvm::Function*> task_runner_bridges_;
    std::map<std::pair<const FuncDecl*, llvm::Constant*>, llvm::Function*> bound_method_thunks_;
    std::unordered_set<const FuncDecl*> may_gc_funcs_;
    std::unordered_map<llvm::Function*, GcFrame> gc_frames_;
    std::vector<StackCandidate> stack_candidates_;
    std::unordered_map<size_t, std::unordered_map<std::string, VarStorage>> globals_;
    std::unordered_map<const StaticObject*, llvm::GlobalVariable*> static_objects_;
    std::vector<const StaticObject*> static_maps_;
    size_t emitted_static_maps_ = 0;
    llvm::BasicBlock* static_init_ = nullptr; // the body of __baf_static_init, complete once every function is emitted

    std::map<std::string, DebugUnit> debug_units_; // by package directory
    std::unordered_map<std::string, llvm::DIFile*> debug_files_;
    std::unordered_map<const Type*, llvm::DIType*> debug_types_;
};

} // namespace baf_lang::codegen_detail
