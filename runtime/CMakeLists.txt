set(BAF_RUNTIME_SOURCES
    src/sys.cpp
    src/mem.cpp
    src/mem_stubs.cpp
    src/alloc.cpp
    src/thread_state.cpp
    src/inline_fastpaths.cpp
    src/gc.cpp
    src/gc_mark.cpp
    src/gc_sweep.cpp
    src/gc_spans.cpp
    src/gc_footprint.cpp
    src/gc_settings.cpp
    src/tasks.cpp
    src/time.cpp
    src/os.cpp
    src/signal.cpp
    src/io.cpp
    src/format_float.cpp
    src/html.cpp
    src/json.cpp
    src/slice.cpp
    src/crypto_aes.cpp
    src/crypto_sha256.cpp
    src/trace.cpp
)

if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)$")
    # The freestanding runtime cannot call the compiler's outlined atomic helpers.
    set(BAF_RUNTIME_ARCH_OPTIONS -mno-outline-atomics)
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64)$")
    # Task stacks are segmented: every function checks its frame against the
    # stack limit at %fs:112 and continues on a new segment when it is full.
    set(BAF_RUNTIME_PROGRAM_OPTIONS -fsplit-stack)
else()
    message(FATAL_ERROR "Baf runtime does not support ${CMAKE_SYSTEM_PROCESSOR}")
endif()

option(BAF_GC_VERIFY "Collect constantly and check every concurrent mark against a full trace" OFF)
if(BAF_GC_VERIFY)
    list(APPEND BAF_RUNTIME_ARCH_OPTIONS -DBAF_GC_VERIFY)
endif()

add_library(baf_runtime STATIC ${BAF_RUNTIME_SOURCES})

target_include_directories(baf_runtime PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)

set_target_properties(baf_runtime PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    CXX_SCAN_FOR_MODULES OFF
)

target_compile_options(baf_runtime PRIVATE
    ${BAF_RUNTIME_ARCH_OPTIONS}
    -ffreestanding
    -fno-exceptions
    -fno-rtti
    -fno-stack-protector
    -fno-builtin
    # Stack traces walk the chain of frame pointers.
    -fno-omit-frame-pointer
    -Wall
    -Wextra
)

find_program(BAF_CLANGXX NAMES clang++ HINTS "${LLVM_TOOLS_BINARY_DIR}" REQUIRED)
find_program(BAF_LLVM_LINK NAMES llvm-link HINTS "${LLVM_TOOLS_BINARY_DIR}" REQUIRED)
find_program(BAF_LLVM_AR NAMES llvm-ar HINTS "${LLVM_TOOLS_BINARY_DIR}" REQUIRED)

set(BAF_RUNTIME_INLINE_SOURCES
    src/inline_fastpaths.cpp
    src/html.cpp
    src/json.cpp
    src/mem.cpp
    src/slice.cpp
)

set(BAF_RUNTIME_BC_DIR "${CMAKE_CURRENT_BINARY_DIR}/bc")
file(MAKE_DIRECTORY "${BAF_RUNTIME_BC_DIR}")

set(BAF_RUNTIME_BC_FILES "")
foreach(src_rel IN LISTS BAF_RUNTIME_INLINE_SOURCES)
    get_filename_component(src_name "${src_rel}" NAME_WE)
    set(src_abs "${CMAKE_CURRENT_SOURCE_DIR}/${src_rel}")
    set(bc_out "${BAF_RUNTIME_BC_DIR}/${src_name}.bc")
    add_custom_command(
        OUTPUT "${bc_out}"
        COMMAND "${BAF_CLANGXX}"
            -std=c++23
            -O2
            -ffreestanding
            -fno-exceptions
            -fno-rtti
            -fno-stack-protector
            -fno-builtin
            -fno-omit-frame-pointer
            -fPIC
            ${BAF_RUNTIME_ARCH_OPTIONS}
            ${BAF_RUNTIME_PROGRAM_OPTIONS}
            -I "${CMAKE_CURRENT_SOURCE_DIR}/include"
            -MMD -MF "${bc_out}.d" -MT "${bc_out}"
            -c -emit-llvm
            "${src_abs}"
            -o "${bc_out}"
        DEPENDS "${src_abs}"
        DEPFILE "${bc_out}.d"
        COMMENT "Compiling Baf runtime bitcode: ${src_rel}"
        VERBATIM
    )
    list(APPEND BAF_RUNTIME_BC_FILES "${bc_out}")
endforeach()

set(BAF_RUNTIME_BC "${CMAKE_CURRENT_BINARY_DIR}/baf_runtime.bc")
add_custom_command(
    OUTPUT "${BAF_RUNTIME_BC}"
    COMMAND "${BAF_LLVM_LINK}" ${BAF_RUNTIME_BC_FILES} -o "${BAF_RUNTIME_BC}"
    DEPENDS ${BAF_RUNTIME_BC_FILES}
    COMMENT "Linking Baf runtime bitcode: baf_runtime.bc"
    VERBATIM
)

set(BAF_RUNTIME_OBJ_DIR "${CMAKE_CURRENT_BINARY_DIR}/obj")
file(MAKE_DIRECTORY "${BAF_RUNTIME_OBJ_DIR}")

set(BAF_RUNTIME_OBJ_FILES "")
foreach(src_rel IN LISTS BAF_RUNTIME_SOURCES)
    get_filename_component(src_name "${src_rel}" NAME_WE)
    set(src_abs "${CMAKE_CURRENT_SOURCE_DIR}/${src_rel}")
    set(obj_out "${BAF_RUNTIME_OBJ_DIR}/${src_name}.o")
    # Stack traces run only after a panic, so they are built for size.
    set(src_opt -O3)
    if(src_name STREQUAL "trace")
        set(src_opt -Os)
    endif()
    add_custom_command(
        OUTPUT "${obj_out}"
        COMMAND "${BAF_CLANGXX}"
            -std=c++23
            ${src_opt}
            -ffreestanding
            -fno-exceptions
            -fno-rtti
            -fno-stack-protector
            -fno-builtin
            -fno-omit-frame-pointer
            -fPIC
            -ffunction-sections
            -fdata-sections
            ${BAF_RUNTIME_ARCH_OPTIONS}
            ${BAF_RUNTIME_PROGRAM_OPTIONS}
            -I "${CMAKE_CURRENT_SOURCE_DIR}/include"
            -MMD -MF "${obj_out}.d" -MT "${obj_out}"
            -c
            "${src_abs}"
            -o "${obj_out}"
        DEPENDS "${src_abs}"
        DEPFILE "${obj_out}.d"
        COMMENT "Compiling Baf runtime object: ${src_rel}"
        VERBATIM
    )
    list(APPEND BAF_RUNTIME_OBJ_FILES "${obj_out}")
endforeach()

set(BAF_RUNTIME_PRECOMPILED_A "${CMAKE_CURRENT_BINARY_DIR}/libbaf_runtime_precompiled.a")
add_custom_command(
    OUTPUT "${BAF_RUNTIME_PRECOMPILED_A}"
    COMMAND "${CMAKE_COMMAND}" -E rm -f "${BAF_RUNTIME_PRECOMPILED_A}"
    COMMAND "${BAF_LLVM_AR}" rcs "${BAF_RUNTIME_PRECOMPILED_A}" ${BAF_RUNTIME_OBJ_FILES}
    DEPENDS ${BAF_RUNTIME_OBJ_FILES}
    COMMENT "Archiving precompiled Baf runtime: libbaf_runtime_precompiled.a"
    VERBATIM
)

set(BAF_EMBEDDED_RT_CPP "${CMAKE_CURRENT_BINARY_DIR}/embedded_runtime.cpp")
add_custom_command(
    OUTPUT "${BAF_EMBEDDED_RT_CPP}"
    COMMAND "${CMAKE_COMMAND}"
        "-DINPUT_FILE=${BAF_RUNTIME_BC}"
        "-DOUTPUT_FILE=${BAF_EMBEDDED_RT_CPP}"
        "-DSYMBOL_NAME=kEmbeddedRuntimeBitcode"
        -P "${CMAKE_SOURCE_DIR}/cmake/embed_binary.cmake"
    DEPENDS "${BAF_RUNTIME_BC}" "${CMAKE_SOURCE_DIR}/cmake/embed_binary.cmake"
    COMMENT "Embedding Baf runtime bitcode into C++ source"
    VERBATIM
)

set(BAF_EMBEDDED_RT_ARCHIVE_CPP "${CMAKE_CURRENT_BINARY_DIR}/embedded_runtime_archive.cpp")
add_custom_command(
    OUTPUT "${BAF_EMBEDDED_RT_ARCHIVE_CPP}"
    COMMAND "${CMAKE_COMMAND}"
        "-DINPUT_FILE=${BAF_RUNTIME_PRECOMPILED_A}"
        "-DOUTPUT_FILE=${BAF_EMBEDDED_RT_ARCHIVE_CPP}"
        "-DSYMBOL_NAME=kEmbeddedRuntimeArchive"
        -P "${CMAKE_SOURCE_DIR}/cmake/embed_binary.cmake"
    DEPENDS "${BAF_RUNTIME_PRECOMPILED_A}" "${CMAKE_SOURCE_DIR}/cmake/embed_binary.cmake"
    COMMENT "Embedding Baf runtime archive into C++ source"
    VERBATIM
)

add_library(baf_runtime_embedded STATIC
    "${BAF_EMBEDDED_RT_CPP}"
    "${BAF_EMBEDDED_RT_ARCHIVE_CPP}"
)
set_target_properties(baf_runtime_embedded PROPERTIES CXX_SCAN_FOR_MODULES OFF)
