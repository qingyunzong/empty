add_executable(sparse_verify_bench bench_sparse_verify.cpp)
target_link_libraries(sparse_verify_bench PRIVATE sparse_verify)
target_compile_options(sparse_verify_bench PRIVATE
    -Wall -Wextra -Wpedantic -Wshadow
)
