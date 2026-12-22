cmake_minimum_required(VERSION 3.28)
project(baf_lang LANGUAGES C CXX)

# The release workflow supplies the version from the Git tag. For source
# builds, use Git metadata when available and fall back to a development version.
set(BAF_VERSION "0.0.0-dev")
if(NOT "$ENV{BAF_BUILD_VERSION}" STREQUAL "")
    set(BAF_VERSION "$ENV{BAF_BUILD_VERSION}")
elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/.git")
    find_package(Git QUIET)
    if(Git_FOUND)
        execute_process(
            COMMAND "${GIT_EXECUTABLE}" describe --tags --match "v[0-9]*.[0-9]*.[0-9]*" --always --dirty
            WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
            OUTPUT_VARIABLE baf_git_version
            OUTPUT_STRIP_TRAILING_WHITESPACE
            ERROR_QUIET
        )
        if(baf_git_version MATCHES "^v([0-9]+\\.[0-9]+\\.[0-9]+(-[0-9]+-g[0-9a-f]+)?(-dirty)?)$")
            set(BAF_VERSION "${CMAKE_MATCH_1}")
        elseif(baf_git_version MATCHES "^[0-9a-f]+(-dirty)?$")
            set(BAF_VERSION "0.0.0-dev-${baf_git_version}")
        endif()
    endif()
endif()
if(NOT BAF_VERSION MATCHES "^[0-9]+\\.[0-9]+\\.[0-9]+(-[0-9A-Za-z.-]+)?$")
    message(FATAL_ERROR "Invalid Baf version: ${BAF_VERSION}")
endif()
message(STATUS "Baf version: ${BAF_VERSION}")

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(BAF_STATIC_LLVM "Force static linking against LLVM component libraries" OFF)
option(BAF_STATIC_EXE "Statically link the baf compiler executable (-static)" OFF)

enable_testing()

find_package(LLVM REQUIRED CONFIG)
message(STATUS "Found LLVM ${LLVM_PACKAGE_VERSION} (${LLVM_CMAKE_DIR})")

find_package(LLD REQUIRED CONFIG)
message(STATUS "Found LLD (${LLD_CMAKE_DIR})")

add_subdirectory(runtime)
add_subdirectory(compiler)

include(GNUInstallDirs)
install(TARGETS baf RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
set(BAF_STDLIB_INSTALL_DIR "${CMAKE_INSTALL_DATADIR}/baf/std")
install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/std/"
    DESTINATION "${BAF_STDLIB_INSTALL_DIR}"
)
install(FILES
    "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE"
    "${CMAKE_CURRENT_SOURCE_DIR}/compiler/TOMLPLUSPLUS-LICENSE.txt"
    DESTINATION "${CMAKE_INSTALL_DATADIR}/baf"
)

# Prune the previous source installation after the new files have been copied.
string(CONFIGURE [=[
    if("$ENV{BAF_PRUNE_STDLIB}" STREQUAL "1")
        set(baf_std_dir "@BAF_STDLIB_INSTALL_DIR@")
        if(NOT IS_ABSOLUTE "${baf_std_dir}")
            set(baf_std_dir "${CMAKE_INSTALL_PREFIX}/${baf_std_dir}")
        endif()
        execute_process(
            COMMAND find . -depth -mindepth 1 -exec bash -c [==[
                src_dir=$1
                shift
                for entry; do
                    if [[ -e "$src_dir/$entry" || -L "$src_dir/$entry" ]]; then
                        continue
                    fi
                    if [[ -d "$entry" && ! -L "$entry" ]]; then
                        rmdir -- "$entry" || exit 1
                    else
                        rm -f -- "$entry" || exit 1
                    fi
                done
            ]==] bash "@CMAKE_CURRENT_SOURCE_DIR@/std" "{}" +
            WORKING_DIRECTORY "$ENV{DESTDIR}${baf_std_dir}"
            COMMAND_ERROR_IS_FATAL ANY
        )
    endif()
]=] BAF_PRUNE_STDLIB_CODE @ONLY)
install(CODE "${BAF_PRUNE_STDLIB_CODE}")

string(TOLOWER "${CMAKE_SYSTEM_NAME}" BAF_OS_LOWER)
set(CPACK_GENERATOR "TGZ")
set(CPACK_PACKAGE_NAME "baf")
set(CPACK_PACKAGE_VERSION "${BAF_VERSION}")
set(CPACK_PACKAGE_FILE_NAME "baf-${BAF_VERSION}-${BAF_OS_LOWER}-${CMAKE_SYSTEM_PROCESSOR}")
set(CPACK_INCLUDE_TOPLEVEL_DIRECTORY ON)
set(CPACK_STRIP_FILES ON)
include(CPack)

# Test suites, each selectable by label: ctest -L unit|std|errors|programs|cli.
# tests/README.md describes them.
#   unit      C++ tests of the compiler and runtime (compiler/tests)
#   std       every *.test.baf under std/, found by `baf test std`, in both profiles
#   errors    programs that must fail to compile, with the errors they expect (tests/errors)
#   programs  tests/e2e programs, whose output must match their .out files
#   cli       panics on stderr, exit statuses and the baf command (tests/cli/*.sh)
set(BAF_CONSTANT_TIME "1" CACHE STRING "Constant-time check mode for optimized std tests: 0/empty, 1 (run if available, warn if skipped), or required")
foreach(profile debug optimized)
    # Constant-time checks count instructions, which only optimized code
    # makes meaningful (std/crypto/internal/insncount).
    set(std_env "BAF_STD_DIR=${CMAKE_CURRENT_SOURCE_DIR}/std")
    if(profile STREQUAL "optimized" AND NOT BAF_CONSTANT_TIME STREQUAL "" AND NOT BAF_CONSTANT_TIME STREQUAL "0")
        list(APPEND std_env "BAF_CONSTANT_TIME=${BAF_CONSTANT_TIME}")
    endif()
    add_test(
        NAME baf_std_tests_${profile}
        COMMAND "$<TARGET_FILE:baf>" test std --${profile}
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    )
    set_tests_properties(baf_std_tests_${profile} PROPERTIES
        LABELS std
        ENVIRONMENT "${std_env}"
        # A run that finds no tests exits 0, so fail it on its summary.
        FAIL_REGULAR_EXPRESSION "(^|\n)0 passed, "
    )
endforeach()

add_test(
    NAME baf_error_tests
    COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_errors.sh" "$<TARGET_FILE:baf>"
)
set_tests_properties(baf_error_tests PROPERTIES
    LABELS errors
    ENVIRONMENT "BAF_STD_DIR=${CMAKE_CURRENT_SOURCE_DIR}/std"
)

add_test(
    NAME baf_program_tests
    COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_programs.sh" "$<TARGET_FILE:baf>"
)
set_tests_properties(baf_program_tests PROPERTIES
    LABELS programs
    ENVIRONMENT "BAF_STD_DIR=${CMAKE_CURRENT_SOURCE_DIR}/std"
)

# One test per script, so ctest runs them in parallel.
file(GLOB BAF_CLI_TEST_SCRIPTS CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/tests/cli/*.sh")
list(FILTER BAF_CLI_TEST_SCRIPTS EXCLUDE REGEX "/lib\\.sh$")
foreach(script ${BAF_CLI_TEST_SCRIPTS})
    get_filename_component(topic "${script}" NAME_WE)
    add_test(NAME baf_cli_${topic} COMMAND bash "${script}" "$<TARGET_FILE:baf>")
    set_tests_properties(baf_cli_${topic} PROPERTIES LABELS cli)
endforeach()
