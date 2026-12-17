cmake_minimum_required(VERSION 3.28)
project(baf_lang VERSION 0.2.0 LANGUAGES C CXX)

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
install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/compiler/TOMLPLUSPLUS-LICENSE.txt"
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
set(CPACK_PACKAGE_VERSION "${PROJECT_VERSION}")
set(CPACK_PACKAGE_FILE_NAME "baf-${PROJECT_VERSION}-${BAF_OS_LOWER}-${CMAKE_SYSTEM_PROCESSOR}")
set(CPACK_INCLUDE_TOPLEVEL_DIRECTORY ON)
set(CPACK_STRIP_FILES ON)
include(CPack)

add_test(
    NAME baf_e2e_tests
    COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_e2e.sh"
            "$<TARGET_FILE:baf>"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/e2e"
)
set_tests_properties(baf_e2e_tests PROPERTIES DEPENDS "baf")
