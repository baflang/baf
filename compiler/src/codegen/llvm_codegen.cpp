#include "codegen/target.hpp"
#include "codegen/llvm_codegen_internal.hpp"

#include <llvm/Analysis/CGSCCPassManager.h>
#include <llvm/Analysis/LoopAnalysisManager.h>
#include <llvm/Bitcode/BitcodeReader.h>
#include <llvm/Bitcode/BitcodeWriter.h>
#include <llvm/IR/GlobalAlias.h>
#include <llvm/IR/LegacyPassManager.h>
#include <llvm/IR/PassManager.h>
#include <llvm/IR/DebugInfo.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Linker/Linker.h>
#include <llvm/MC/MCSubtargetInfo.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/Passes/OptimizationLevel.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Support/CodeGen.h>
#include <llvm/Support/Error.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Target/TargetMachine.h>
#include <llvm/Target/TargetOptions.h>
#include <llvm/TargetParser/Host.h>
#include <llvm/TargetParser/SubtargetFeature.h>
#include <llvm/TargetParser/Triple.h>
#include <llvm/Transforms/IPO/GlobalDCE.h>
#include <llvm/Transforms/IPO/StripDeadPrototypes.h>
#include <llvm/Transforms/Utils/Cloning.h>

#include <algorithm>
#include <format>
#include <mutex>
#include <print>
#include <unordered_set>
#include <utility>

namespace baf_lang {

namespace codegen_detail {

namespace {

void ensure_llvm_targets_initialized() {
    static std::once_flag once;
    std::call_once(once, []() {
        llvm::InitializeNativeTarget();
        llvm::InitializeNativeTargetAsmPrinter();
        llvm::InitializeNativeTargetAsmParser();
        // Releases contain only the native target.
#if !defined(BAF_NATIVE_TARGET_ONLY)
        llvm::InitializeAllTargetInfos();
        llvm::InitializeAllTargets();
        llvm::InitializeAllTargetMCs();
        llvm::InitializeAllAsmPrinters();
        llvm::InitializeAllAsmParsers();
#endif
    });
}

} // namespace

CodegenImpl::CodegenImpl(std::vector<PackageView> packages, EntryMode entry_mode,
                         const SemaResult& sema, BuildProfile profile,
                         DiagnosticEngine& diag, std::string_view module_name, bool report_escapes,
                         std::string_view target_cpu, int test_results_fd)
    : packages_(std::move(packages)),
      entry_mode_(entry_mode),
      test_results_fd_(test_results_fd),
      sema_(sema),
      profile_(profile),
      diag_(diag),
      report_escapes_(report_escapes),
      target_cpu_(target_cpu),
      ctx_(std::make_unique<llvm::LLVMContext>()),
      mod_(std::make_unique<llvm::Module>(std::string(module_name), *ctx_)),
      builder_(*ctx_) {}

CodegenImpl::~CodegenImpl() = default;

void CodegenImpl::report_heap_escape(std::string_view file, SourceSpan span, std::string_view description,
                                    std::string_view reason) {
    if (!report_escapes_) return;
    if (file.empty()) file = mod_->getModuleIdentifier();
    heap_escapes_.try_emplace(
        std::make_tuple(std::string(file), span.start.line, span.start.col, std::string(description)),
        reason);
}

bool CodegenImpl::compile(bool link_runtime, bool escapes_only) {
    ensure_llvm_targets_initialized();

    llvm::Triple target_triple(target_triple_name());
    if (!target_triple.isOSLinux() ||
        (target_triple.getArch() != llvm::Triple::x86_64 &&
         target_triple.getArch() != llvm::Triple::aarch64)) {
        diag_.report_error(SourceLoc{}, std::format("unsupported target '{}'", target_triple.str()));
        return false;
    }
    mod_->setTargetTriple(target_triple);

    std::string lookup_err;
    const llvm::Target* target = llvm::TargetRegistry::lookupTarget(target_triple, lookup_err);
    if (!target) {
        diag_.report_error(SourceLoc{}, std::format("LLVM target lookup failed: {}", lookup_err));
        return false;
    }

    llvm::TargetOptions opt;
    const bool optimized = profile_ == BuildProfile::Optimized;
    llvm::StringRef cpu = "generic";
    llvm::SubtargetFeatures features;
    const std::string_view requested_cpu =
        target_cpu_.empty() ? std::string_view("generic") : std::string_view(target_cpu_);
    if (requested_cpu == "native") {
        cpu = llvm::sys::getHostCPUName();
        for (const auto& feature : llvm::sys::getHostCPUFeatures()) {
            features.AddFeature(feature.getKey(), feature.getValue());
        }
    } else if (requested_cpu != "generic") {
        std::unique_ptr<llvm::MCSubtargetInfo> sti(target->createMCSubtargetInfo(target_triple, "", ""));
        if (!sti || !sti->isCPUStringValid(requested_cpu)) {
            diag_.report_error(SourceLoc{}, std::format("unknown target CPU '{}'", requested_cpu));
            return false;
        }
        cpu = requested_cpu;
    }
    if (target_triple.getArch() == llvm::Triple::aarch64) {
        features.AddFeature("outline-atomics", false);
    }
    if (runtime_code_ == RuntimeCode::Unit) {
        // Programs leave out the parts of the runtime that they do not use.
        opt.FunctionSections = true;
        opt.DataSections = true;
    }
    llvm::CodeGenOptLevel cg_opt = optimized ? llvm::CodeGenOptLevel::Aggressive
                                             : llvm::CodeGenOptLevel::None;
    tm_.reset(target->createTargetMachine(target_triple, cpu, features.getString(), opt,
                                          llvm::Reloc::PIC_, std::nullopt, cg_opt));
    if (!tm_) {
        diag_.report_error(SourceLoc{}, "failed to create LLVM TargetMachine");
        return false;
    }
    mod_->setDataLayout(tm_->createDataLayout());
    init_debug_info();

    init_builtin_types();
    declare_runtime_functions();
    declare_struct_types();
    declare_globals();
    compute_may_gc_funcs();

    if (!escapes_only && (entry_mode_ != EntryMode::Main || sema_.entry_main != nullptr)) {
        emit_start_wrapper();
        // The C++ runtime may call these even if no Baf code does.
        for (const PackageView& pkg : packages_) {
            if (runtime_code_ == RuntimeCode::Separate) break;
            for (const File* f : pkg.files) {
                for (const auto& decl : f->decls) {
                    if (const auto* fn = std::get_if<FuncDecl>(&decl.node); fn != nullptr && fn->is_exported) {
                        get_llvm_func(fn);
                    }
                }
            }
        }
    } else {
        for (const PackageView& pkg : packages_) {
            for (const File* f : pkg.files) {
                for (const auto& decl : f->decls) {
                    if (const auto* fn = std::get_if<FuncDecl>(&decl.node)) {
                        if (!fn->is_extern && !fn->is_intrinsic && sema_.func_sigs.contains(fn)) {
                            get_llvm_func(fn);
                        }
                    }
                }
            }
        }
        for (const auto& mf : sema_.mono_funcs) {
            if (!mf.decl->is_extern && !mf.decl->is_intrinsic && sema_.func_sigs.contains(mf.decl.get())) {
                get_llvm_func(mf.decl.get());
            }
        }
    }

    // A runtime itab can call methods not yet emitted, and their bodies can box
    // more types or convert to more interfaces, so repeat until nothing is new.
    size_t emitted = 0;
    bool found_more = false;
    do {
        for (; emitted < pending_funcs_.size(); ++emitted) {
            auto [pkg_id, fn] = pending_funcs_[emitted];
            emit_function(pkg_id, *fn);
        }
        // Both have to run, even if the first finds something.
        const bool filled_maps = emit_static_maps();
        found_more = add_runtime_itabs() || filled_maps;
    } while (found_more);
    finish_runtime_itabs();
    if (runtime_code_ != RuntimeCode::Unit) emit_static_roots();

    match_calling_conventions();
    lower_large_values();
    align_packed_accesses();
    if (profile_ == BuildProfile::Optimized) {
        optimize_gc_storage();
    }
    for (const auto& [site, reason] : heap_escapes_) {
        const auto& [file, line, col, description] = site;
        std::println(stderr, "{}:{}:{}: {}{} escapes to heap ({})",
                     file, line, col, escapes_only ? "hint: " : "", description, reason);
    }
    if (escapes_only) return !diag_.has_errors();
    insert_write_barriers();
    finish_debug_info();
    if (runtime_code_ == RuntimeCode::Unit) {
        // Stack traces leave out the functions without debug info.
        llvm::StripDebugInfo(*mod_);
    }

    std::string verify_err;
    llvm::raw_string_ostream verify_os(verify_err);
    if (llvm::verifyModule(*mod_, &verify_os)) {
        diag_.report_error(SourceLoc{}, std::format("LLVM IR verification failed:\n{}", verify_err));
        return false;
    }

    if (link_runtime) {
        llvm::ModuleAnalysisManager mam;
        llvm::PassBuilder pb(tm_.get());
        pb.registerModuleAnalyses(mam);

        llvm::ModulePassManager mpm;
        mpm.addPass(llvm::GlobalDCEPass());
        mpm.run(*mod_, mam);
    }

    if (link_runtime && profile_ == BuildProfile::Optimized) {
        if (!runtime_bitcode_.empty() && !link_runtime_bitcode()) {
            return false;
        }
        std::string merged_verify_err;
        llvm::raw_string_ostream merged_verify_os(merged_verify_err);
        if (llvm::verifyModule(*mod_, &merged_verify_os)) {
            diag_.report_error(SourceLoc{},
                               std::format("LLVM IR verification failed after runtime link:\n{}",
                                           merged_verify_err));
            return false;
        }
    }

    if (profile_ == BuildProfile::Optimized) {
        optimize_module(*mod_, *tm_);
    }
    if (runtime_code_ == RuntimeCode::Unit) {
        share_runtime_symbols();
    }

    return !diag_.has_errors();
}

void CodegenImpl::optimize_module(llvm::Module& mod, llvm::TargetMachine& tm) {
    llvm::LoopAnalysisManager lam;
    llvm::FunctionAnalysisManager fam;
    llvm::CGSCCAnalysisManager cgam;
    llvm::ModuleAnalysisManager mam;

    llvm::PassBuilder pb(&tm);
    pb.registerModuleAnalyses(mam);
    pb.registerCGSCCAnalyses(cgam);
    pb.registerFunctionAnalyses(fam);
    pb.registerLoopAnalyses(lam);
    pb.crossRegisterProxies(lam, fam, cgam, mam);

    llvm::ModulePassManager mpm = pb.buildPerModuleDefaultPipeline(llvm::OptimizationLevel::O3);
    mpm.run(mod, mam);
}

// Gives everything in the prebuilt runtime that its small functions may use a
// name that programs can refer to.
void CodegenImpl::share_runtime_symbols() {
    const auto share = [](llvm::GlobalValue& value) {
        if (value.isDeclaration() || !value.hasLocalLinkage()) return;
        value.setName(value.getName() + ".rt");
        value.setLinkage(llvm::GlobalValue::ExternalLinkage);
    };
    for (llvm::Function& fn : *mod_) share(fn);
    for (llvm::GlobalVariable& global : mod_->globals()) {
        if (!global.isConstant()) share(global);
    }
}

// Writes the functions that are worth inlining as bitcode, without debug info,
// so that their code gets the location of the call.
bool CodegenImpl::write_runtime_bitcode(const std::string& path) {
    constexpr unsigned kMaxInlineInstructions = 60;
    llvm::ValueToValueMapTy value_map;
    const auto mod = llvm::CloneModule(*mod_, value_map);
    mod->removeModuleInlineAsm();
    for (llvm::Function& fn : *mod) {
        if (fn.isDeclaration()) continue;
        if (fn.hasFnAttribute(llvm::Attribute::NoInline) || fn.hasAvailableExternallyLinkage() || fn.isInterposable() ||
            fn.getCallingConv() != llvm::CallingConv::C ||
            (fn.getInstructionCount() > kMaxInlineInstructions && !fn.hasFnAttribute(llvm::Attribute::InlineHint))) {
            fn.deleteBody();
        }
    }
    for (llvm::GlobalVariable& global : mod->globals()) {
        if (global.isDeclaration() || global.hasLocalLinkage()) continue;
        global.setInitializer(nullptr);
        global.setLinkage(llvm::GlobalValue::ExternalLinkage);
    }
    llvm::ModuleAnalysisManager mam;
    llvm::PassBuilder pb;
    pb.registerModuleAnalyses(mam);
    llvm::ModulePassManager mpm;
    mpm.addPass(llvm::GlobalDCEPass());
    mpm.addPass(llvm::StripDeadPrototypesPass());
    mpm.run(*mod, mam);

    std::error_code ec;
    llvm::raw_fd_ostream dest(path, ec, llvm::sys::fs::OF_None);
    if (ec) {
        diag_.report_error(SourceLoc{}, std::format("cannot open '{}': {}", path, ec.message()));
        return false;
    }
    llvm::WriteBitcodeToFile(*mod, dest);
    return true;
}

// Lets LLVM inline the prebuilt runtime's small functions. The linker resolves
// the calls that remain.
bool CodegenImpl::link_runtime_bitcode() {
    auto parsed = llvm::parseBitcodeFile(llvm::MemoryBufferRef(runtime_bitcode_, "runtime.bc"), *ctx_);
    if (!parsed) {
        diag_.report_error(SourceLoc{}, std::format("failed to parse the runtime's bitcode: {}",
                                                    llvm::toString(parsed.takeError())));
        return false;
    }
    std::vector<std::string> functions;
    for (const llvm::Function& fn : **parsed) {
        if (!fn.isDeclaration()) functions.push_back(fn.getName().str());
    }
    if (llvm::Linker::linkModules(*mod_, std::move(*parsed), llvm::Linker::Flags::LinkOnlyNeeded)) {
        diag_.report_error(SourceLoc{}, "failed to link the runtime's bitcode");
        return false;
    }
    for (const std::string& name : functions) {
        llvm::Function* fn = mod_->getFunction(name);
        if (fn != nullptr && !fn->isDeclaration()) fn->setLinkage(llvm::GlobalValue::AvailableExternallyLinkage);
    }
    if (!sema_.uses_spawn) {
        if (llvm::GlobalVariable* threaded = mod_->getGlobalVariable("baf_rt_threaded")) {
            threaded->setInitializer(llvm::Constant::getNullValue(threaded->getValueType()));
            threaded->setConstant(true);
            threaded->setLinkage(llvm::GlobalValue::AvailableExternallyLinkage);
        }
    }
    return true;
}

// Calls are emitted with the C calling convention. Gives each call to a
// function with another convention, from @hint.PreserveMost, that convention.
// Function values reach such a function through a wrapper that calls it.
void CodegenImpl::match_calling_conventions() {
    for (const auto& [decl, fn] : llvm_funcs_) {
        const llvm::CallingConv::ID conv = fn->getCallingConv();
        if (conv == llvm::CallingConv::C) continue;
        for (llvm::Use& use : fn->uses()) {
            auto* call = llvm::dyn_cast<llvm::CallBase>(use.getUser());
            if (call == nullptr || !call->isCallee(&use)) {
                throw std::logic_error(std::format("'{}' is used other than by a call, but has a calling convention "
                                                   "that callers cannot know",
                                                   fn->getName().str()));
            }
            call->setCallingConv(conv);
        }
    }
}

// Loads and stores are emitted with the natural alignment of their type. Lower
// it for fields reached through a packed struct.
void CodegenImpl::align_packed_accesses() {
    if (std::ranges::none_of(struct_llvm_types_, [](const auto& entry) { return entry.second->isPacked(); })) {
        return;
    }
    const llvm::DataLayout& layout = mod_->getDataLayout();
    const auto access_align = [&](llvm::Value* ptr, llvm::Align natural) {
        // Constant addresses may have been folded to byte offsets, which hide
        // the struct type but leave an exact offset from a global.
        llvm::APInt offset(layout.getIndexTypeSizeInBits(ptr->getType()), 0);
        llvm::Value* base = ptr->stripAndAccumulateConstantOffsets(layout, offset, true);
        if (auto* global = llvm::dyn_cast<llvm::GlobalVariable>(base)) {
            return std::min(natural, llvm::commonAlignment(global->getPointerAlignment(layout),
                                                           offset.getZExtValue()));
        }
        while (auto* gep = llvm::dyn_cast<llvm::GEPOperator>(ptr)) {
            if (auto* type = llvm::dyn_cast<llvm::StructType>(gep->getSourceElementType());
                type != nullptr && type->isPacked()) {
                return llvm::Align(1);
            }
            ptr = gep->getPointerOperand();
        }
        return natural;
    };
    for (llvm::Function& fn : *mod_) {
        for (llvm::BasicBlock& block : fn) {
            for (llvm::Instruction& inst : block) {
                if (auto* load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
                    load->setAlignment(access_align(load->getPointerOperand(), load->getAlign()));
                } else if (auto* store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
                    store->setAlignment(access_align(store->getPointerOperand(), store->getAlign()));
                }
            }
        }
    }
}

std::string CodegenImpl::dump_ir() const {
    std::string ir;
    llvm::raw_string_ostream os(ir);
    mod_->print(os, nullptr);
    return ir;
}

// A split-stack prologue that finds no room sets r10 before it calls
// __morestack, but the callers of a preserve_most or preserve_all function
// keep values in r10 (and __morestack uses other registers they keep). So
// such a function becomes a shim without the prologue, whose frame only saves
// registers, around a C-convention body that has one.
void CodegenImpl::split_preserving_functions(llvm::Module& mod) {
    std::vector<llvm::Function*> preserving;
    for (llvm::Function& fn : mod) {
        const llvm::CallingConv::ID conv = fn.getCallingConv();
        if (!fn.isDeclaration() && !fn.hasFnAttribute("baf-no-split-stack") &&
            (conv == llvm::CallingConv::PreserveMost || conv == llvm::CallingConv::PreserveAll)) {
            preserving.push_back(&fn);
        }
    }
    for (llvm::Function* shim : preserving) {
        auto* body = llvm::Function::Create(shim->getFunctionType(), llvm::GlobalValue::InternalLinkage,
                                            shim->getName() + ".body", mod);
        body->copyAttributesFrom(shim);
        body->setCallingConv(llvm::CallingConv::C);
        body->setVisibility(llvm::GlobalValue::DefaultVisibility);
        body->addFnAttr(llvm::Attribute::NoInline);
        body->splice(body->end(), shim);
        for (auto [from, to] : llvm::zip(shim->args(), body->args())) {
            to.takeName(&from);
            from.replaceAllUsesWith(&to);
        }
        body->setSubprogram(shim->getSubprogram());
        shim->setSubprogram(nullptr);

        llvm::IRBuilder<> ir(llvm::BasicBlock::Create(mod.getContext(), "entry", shim));
        std::vector<llvm::Value*> args;
        for (llvm::Argument& arg : shim->args()) args.push_back(&arg);
        llvm::CallInst* call = ir.CreateCall(body, args);
        call->setCallingConv(llvm::CallingConv::C);
        call->setAttributes(body->getAttributes());
        if (shim->getReturnType()->isVoidTy()) {
            ir.CreateRetVoid();
        } else {
            ir.CreateRet(call);
        }
        shim->addFnAttr("baf-no-split-stack");
    }
}

bool CodegenImpl::write_object(const std::string& path) {
    // Stack traces walk the chain of frame pointers. On x86-64, task stacks
    // are segmented: each function checks for room and continues on a new
    // segment when its frame does not fit (see the runtime's __morestack).
    const bool split_stack = mod_->getTargetTriple().getArch() == llvm::Triple::x86_64;
    if (split_stack) split_preserving_functions(*mod_);
    for (llvm::Function& fn : *mod_) {
        if (fn.isDeclaration()) continue;
        fn.addFnAttr("frame-pointer", "all");
        if (split_stack && !fn.isVarArg() && !fn.hasFnAttribute(llvm::Attribute::Naked) &&
            !fn.hasFnAttribute("baf-no-split-stack")) {
            fn.addFnAttr("split-stack");
        }
    }
    std::error_code ec;
    llvm::raw_fd_ostream dest(path, ec, llvm::sys::fs::OF_None);
    if (ec) {
        diag_.report_error(SourceLoc{}, std::format("cannot open object file '{}': {}", path, ec.message()));
        return false;
    }
    llvm::legacy::PassManager pm;
    if (tm_->addPassesToEmitFile(pm, dest, nullptr, llvm::CodeGenFileType::ObjectFile)) {
        diag_.report_error(SourceLoc{}, "TargetMachine cannot emit object file");
        return false;
    }
    pm.run(*mod_);
    dest.flush();
    return true;
}

} // namespace codegen_detail

namespace {

using codegen_detail::CodegenImpl;
using codegen_detail::PackageView;

std::vector<PackageView> make_views(const Program& prog) {
    std::vector<PackageView> views;
    views.reserve(prog.packages.size());
    for (const auto& pkg : prog.packages) {
        PackageView pv;
        pv.id = pkg.id;
        pv.files.reserve(pkg.files.size());
        for (const auto& lf : pkg.files) {
            pv.files.push_back(&lf.ast);
        }
        views.push_back(std::move(pv));
    }
    return views;
}

CodegenImpl::RuntimeCode program_runtime_code(const Program& prog) {
    return prog.has_prebuilt_runtime() ? CodegenImpl::RuntimeCode::Separate : CodegenImpl::RuntimeCode::Whole;
}

} // namespace

LLVMCodegen::LLVMCodegen(DiagnosticEngine& diag, BuildProfile profile, bool report_escapes,
                         std::string_view target_cpu)
    : diag_(diag), profile_(profile), report_escapes_(report_escapes), target_cpu_(target_cpu) {}

std::expected<void, std::string> LLVMCodegen::report_escapes(
    const Program& prog, const SemaResult& sema, std::string_view module_name) {
    CodegenImpl impl(make_views(prog), prog.entry_mode, sema, profile_, diag_, module_name, true, target_cpu_);
    impl.set_runtime_code(program_runtime_code(prog));
    if (!impl.compile(false, true)) {
        return std::unexpected("escape analysis failed");
    }
    return {};
}

std::expected<std::string, std::string> LLVMCodegen::emit_ir(
    const File& file, const SemaResult& sema, std::string_view module_name) {
    std::vector<PackageView> views{PackageView{0, {&file}}};
    CodegenImpl impl(std::move(views), EntryMode::Main, sema, profile_, diag_, module_name,
                     report_escapes_, target_cpu_);
    if (!impl.compile(false)) {
        return std::unexpected("codegen failed");
    }
    return impl.dump_ir();
}

std::expected<std::string, std::string> LLVMCodegen::emit_ir(
    const Program& prog, const SemaResult& sema, std::string_view module_name) {
    CodegenImpl impl(make_views(prog), prog.entry_mode, sema, profile_, diag_, module_name,
                     report_escapes_, target_cpu_);
    impl.set_gc_settings(prog.gc);
    impl.set_runtime_code(program_runtime_code(prog));
    if (!impl.compile(false)) {
        return std::unexpected("codegen failed");
    }
    return impl.dump_ir();
}

std::expected<void, std::string> LLVMCodegen::emit_object(
    const Program& prog, const SemaResult& sema, std::string_view module_name,
    const std::string& obj_path, std::string_view runtime_bitcode, int test_results_fd) {
    CodegenImpl impl(make_views(prog), prog.entry_mode, sema, profile_, diag_, module_name,
                     report_escapes_, target_cpu_, test_results_fd);
    impl.set_gc_settings(prog.gc);
    impl.set_runtime_code(program_runtime_code(prog));
    impl.set_runtime_bitcode(runtime_bitcode);
    if (!impl.compile(true) || !impl.write_object(obj_path)) {
        return std::unexpected("codegen failed");
    }
    return {};
}

std::expected<void, std::string> LLVMCodegen::emit_runtime(
    const Program& prog, const SemaResult& sema, const std::string& obj_path, const std::string& bitcode_path) {
    CodegenImpl impl(make_views(prog), prog.entry_mode, sema, profile_, diag_, "runtime", false, target_cpu_);
    impl.set_runtime_code(CodegenImpl::RuntimeCode::Unit);
    if (!impl.compile(true) || !impl.write_runtime_bitcode(bitcode_path) || !impl.write_object(obj_path)) {
        return std::unexpected("codegen failed");
    }
    return {};
}

} // namespace baf_lang
