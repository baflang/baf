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
install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/std/"
    DESTINATION "${CMAKE_INSTALL_DATADIR}/baf/std"
)
install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/compiler/TOMLPLUSPLUS-LICENSE.txt"
    DESTINATION "${CMAKE_INSTALL_DATADIR}/baf"
)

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

add_test(
    NAME baf_tls_e2e
    COMMAND "${BAF_GO}" run "${CMAKE_CURRENT_SOURCE_DIR}/tests/tls_e2e.go"
            "$<TARGET_FILE:baf>" "${CMAKE_CURRENT_SOURCE_DIR}/tests/e2e/http_tls_client.baf"
)
set_tests_properties(baf_tls_e2e PROPERTIES
    ENVIRONMENT "BAF_STD_DIR=${CMAKE_CURRENT_SOURCE_DIR}/std"
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    TIMEOUT 30
)
