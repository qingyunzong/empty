add_executable(sparse_verify_cli sparse_verify_cli.cpp)
target_link_libraries(sparse_verify_cli PRIVATE sparse_verify)
target_compile_options(sparse_verify_cli PRIVATE
    -Wall -Wextra -Wpedantic -Wshadow
)
