add_executable(compiler_tests
    compiler_tests.cpp
)

target_link_libraries(compiler_tests PRIVATE
    baf_compiler
    baf_runtime
)

target_compile_options(compiler_tests PRIVATE -Wall -Wextra)

add_test(NAME baf_compiler_unit_tests COMMAND compiler_tests)
set_tests_properties(baf_compiler_unit_tests PROPERTIES LABELS unit)
