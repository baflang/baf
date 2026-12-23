find_path(BAF_TOMLPLUSPLUS_INCLUDE_DIR toml++/toml.hpp REQUIRED)

add_library(baf_compiler STATIC
    src/lexer/lexer.cpp
    src/format/formatter.cpp
    src/format/format_command.cpp
    src/parser/parser.cpp
    src/parser/parser_declarations.cpp
    src/parser/parser_expressions.cpp
    src/parser/parser_literals.cpp
    src/parser/parser_lookahead.cpp
    src/parser/parser_statements.cpp
    src/parser/parser_types.cpp
    src/sema/comptime_evaluator.cpp
    src/sema/typechecker.cpp
    src/sema/typechecker_assignments.cpp
    src/sema/typechecker_attr_functions.cpp
    src/sema/typechecker_calls.cpp
    src/sema/typechecker_composites.cpp
    src/sema/typechecker_comptime.cpp
    src/sema/typechecker_expressions.cpp
    src/sema/typechecker_functions.cpp
    src/sema/typechecker_generic_calls.cpp
    src/sema/typechecker_instantiation.cpp
    src/sema/typechecker_intrinsics.cpp
    src/sema/typechecker_packages.cpp
    src/sema/typechecker_reachability.cpp
    src/sema/typechecker_runtime_mode.cpp
    src/sema/typechecker_statements.cpp
    src/sema/typechecker_types.cpp
    src/sema/typechecker_enums.cpp
    src/codegen/llvm_enums.cpp
    src/codegen/llvm_codegen.cpp
    src/codegen/llvm_calls.cpp
    src/codegen/llvm_control_flow.cpp
    src/codegen/llvm_debug_info.cpp
    src/codegen/llvm_declarations.cpp
    src/codegen/llvm_defers.cpp
    src/codegen/llvm_expressions.cpp
    src/codegen/llvm_functions.cpp
    src/codegen/llvm_gc_analysis.cpp
    src/codegen/llvm_gc_descriptors.cpp
    src/codegen/llvm_gc_barriers.cpp
    src/codegen/llvm_gc_opt.cpp
    src/codegen/llvm_gc_storage.cpp
    src/codegen/llvm_large_values.cpp
    src/codegen/llvm_statements.cpp
    src/driver/build_cache.cpp
    src/driver/loader.cpp
    src/driver/project.cpp
    src/driver/driver.cpp
)

target_include_directories(baf_compiler PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    # The size-class table the inlined allocation fast path shares with the runtime.
    "${PROJECT_SOURCE_DIR}/runtime/include"
)
target_include_directories(baf_compiler SYSTEM PRIVATE
    ${LLVM_INCLUDE_DIRS}
    ${LLD_INCLUDE_DIRS}
    ${BAF_TOMLPLUSPLUS_INCLUDE_DIR}
)

separate_arguments(LLVM_DEFS_LIST NATIVE_COMMAND "${LLVM_DEFINITIONS}")
target_compile_definitions(baf_compiler PRIVATE
    ${LLVM_DEFS_LIST}
    BAF_DEFAULT_STD_DIR="${CMAKE_SOURCE_DIR}/std"
)

set_source_files_properties(src/driver/project.cpp PROPERTIES
    COMPILE_DEFINITIONS "BAF_VERSION=\"${BAF_VERSION}\""
)

target_link_libraries(baf_compiler PRIVATE baf_runtime_embedded)

set(BAF_LLVM_COMPONENTS core native irreader bitreader linker ipo passes target support)
if (BAF_STATIC_LLVM)
    if (NOT TARGET LLVMCore)
        message(FATAL_ERROR
            "BAF_STATIC_LLVM=ON was requested, but static LLVM component libraries "
            "(e.g. LLVMCore) are not available in ${LLVM_CMAKE_DIR}. "
            "Point -DLLVM_DIR (and -DLLD_DIR) to a static LLVM+LLD toolchain.")
    endif()
    llvm_map_components_to_libnames(LLVM_LIBS ${BAF_LLVM_COMPONENTS})
    target_link_libraries(baf_compiler PUBLIC ${LLVM_LIBS})
elseif (LLVM_LINK_LLVM_DYLIB)
    target_link_libraries(baf_compiler PUBLIC LLVM)
else()
    llvm_map_components_to_libnames(LLVM_LIBS ${BAF_LLVM_COMPONENTS})
    target_link_libraries(baf_compiler PUBLIC ${LLVM_LIBS})
endif()

target_link_libraries(baf_compiler PUBLIC lldELF lldCommon)

target_compile_options(baf_compiler PRIVATE -Wall -Wextra)

add_executable(baf
    src/main.cpp
)
target_link_libraries(baf PRIVATE baf_compiler)
target_compile_definitions(baf PRIVATE BAF_VERSION="${BAF_VERSION}")
target_compile_options(baf PRIVATE -Wall -Wextra)
if (BAF_STATIC_EXE)
    if (NOT BAF_STATIC_LLVM)
        message(FATAL_ERROR "BAF_STATIC_EXE=ON requires BAF_STATIC_LLVM=ON.")
    endif()
    target_link_options(baf PRIVATE -static)
endif()

add_subdirectory(tests)
