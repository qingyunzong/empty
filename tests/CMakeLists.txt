add_executable(lz4frame_tests
    test_main.cpp
)
target_link_libraries(lz4frame_tests PRIVATE lz4frame_core)
target_compile_options(lz4frame_tests PRIVATE
    -Wall -Wextra -Wconversion -Werror
)
add_test(NAME lz4frame_tests COMMAND lz4frame_tests)
