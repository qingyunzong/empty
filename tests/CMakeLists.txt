add_executable(f2fsro_tests
    test_parser.cpp
)
target_link_libraries(f2fsro_tests PRIVATE f2fs_readonly)
target_compile_options(f2fsro_tests PRIVATE -Wall -Wextra -Wpedantic)
add_test(NAME f2fsro_tests COMMAND f2fsro_tests)

add_executable(f2fsro_fuzz
    fuzz_random.cpp
)
target_link_libraries(f2fsro_fuzz PRIVATE f2fs_readonly)
target_compile_options(f2fsro_fuzz PRIVATE -Wall -Wextra -Wpedantic)
add_test(NAME f2fsro_fuzz COMMAND f2fsro_fuzz 2000)

add_executable(f2fsro_benchmark
    benchmark.cpp
)
target_link_libraries(f2fsro_benchmark PRIVATE f2fs_readonly)
target_compile_options(f2fsro_benchmark PRIVATE -Wall -Wextra -Wpedantic)
