add_executable(blobdb_tests
    test_main.cpp
    test_roundtrip.cpp
    test_snapshot_gc.cpp
    test_garbage_gc.cpp
    test_corruption.cpp
)
target_link_libraries(blobdb_tests PRIVATE mini_blobdb)
target_compile_options(blobdb_tests PRIVATE -Wall -Wextra -Wconversion -Werror)
add_test(NAME blobdb_tests COMMAND blobdb_tests)
