add_executable(sparse_verify_tests test_sparse_verify.cpp)
target_link_libraries(sparse_verify_tests PRIVATE sparse_verify)
target_compile_options(sparse_verify_tests PRIVATE
    -Wall -Wextra -Wpedantic -Wshadow
)
add_test(NAME sparse_verify_tests COMMAND sparse_verify_tests)
