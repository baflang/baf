set(BAF_RUNTIME_SOURCES
    src/sys.cpp
    src/mem.cpp
    src/mem_stubs.cpp
    src/alloc.cpp
    src/thread_state.cpp
    src/inline_fastpaths.cpp
    src/gc.cpp
    src/gc_collect.cpp
    src/gc_collect_parallel.cpp
    src/gc_spans.cpp
    src/tasks.cpp
    src/sync.cpp
    src/time.cpp
    src/math.cpp
    src/os.cpp
    src/io.cpp
    src/net.cpp
    src/net_helper.cpp
    src/format_float.cpp
    src/json.cpp
    src/slice.cpp
    src/map.cpp
    src/testing.cpp
)

# Lower sqrt directly without the libc errno path.
set_source_files_properties(src/math.cpp PROPERTIES COMPILE_OPTIONS -fno-math-errno)

if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)$")
    set(BAF_GO_ARCH arm64)
    # The freestanding runtime cannot call the compiler's outlined atomic helpers.
    set(BAF_RUNTIME_ARCH_OPTIONS -mno-outline-atomics)
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64)$")
    set(BAF_GO_ARCH amd64)
else()
    message(FATAL_ERROR "Baf runtime does not support ${CMAKE_SYSTEM_PROCESSOR}")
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
    -Wall
    -Wextra
)

find_program(BAF_CLANGXX NAMES clang++ HINTS "${LLVM_TOOLS_BINARY_DIR}" REQUIRED)
find_program(BAF_LLVM_LINK NAMES llvm-link HINTS "${LLVM_TOOLS_BINARY_DIR}" REQUIRED)
find_program(BAF_LLVM_AR NAMES llvm-ar HINTS "${LLVM_TOOLS_BINARY_DIR}" REQUIRED)

set(BAF_RUNTIME_INLINE_SOURCES
    src/inline_fastpaths.cpp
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
            -fPIC
            ${BAF_RUNTIME_ARCH_OPTIONS}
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
    get_property(src_compile_options SOURCE "${src_rel}" PROPERTY COMPILE_OPTIONS)
    set(src_abs "${CMAKE_CURRENT_SOURCE_DIR}/${src_rel}")
    set(obj_out "${BAF_RUNTIME_OBJ_DIR}/${src_name}.o")
    add_custom_command(
        OUTPUT "${obj_out}"
        COMMAND "${BAF_CLANGXX}"
            -std=c++23
            -O3
            -ffreestanding
            -fno-exceptions
            -fno-rtti
            -fno-stack-protector
            -fno-builtin
            -fPIC
            -ffunction-sections
            -fdata-sections
            ${BAF_RUNTIME_ARCH_OPTIONS}
            ${src_compile_options}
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

find_program(BAF_GO NAMES go REQUIRED)
set(BAF_NET_HELPER_BIN "${CMAKE_CURRENT_BINARY_DIR}/baf-net")
add_custom_command(
    OUTPUT "${BAF_NET_HELPER_BIN}"
    COMMAND "${CMAKE_COMMAND}" -E env GOOS=linux GOARCH=${BAF_GO_ARCH} CGO_ENABLED=0
        "${BAF_GO}" build -trimpath "-ldflags=-s -w" -o "${BAF_NET_HELPER_BIN}"
        "${CMAKE_CURRENT_SOURCE_DIR}/nethelper/main.go"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/nethelper/main.go"
    VERBATIM
)
configure_file(nethelper/image.S.in "${CMAKE_CURRENT_BINARY_DIR}/baf_net_image.S" @ONLY)
set(BAF_NET_HELPER_OBJ "${BAF_RUNTIME_OBJ_DIR}/baf_net_image.o")
add_custom_command(
    OUTPUT "${BAF_NET_HELPER_OBJ}"
    COMMAND "${BAF_CLANGXX}" -c "${CMAKE_CURRENT_BINARY_DIR}/baf_net_image.S" -o "${BAF_NET_HELPER_OBJ}"
    DEPENDS "${BAF_NET_HELPER_BIN}" "${CMAKE_CURRENT_BINARY_DIR}/baf_net_image.S"
    VERBATIM
)
list(APPEND BAF_RUNTIME_OBJ_FILES "${BAF_NET_HELPER_OBJ}")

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
