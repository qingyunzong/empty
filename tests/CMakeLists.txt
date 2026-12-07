add_executable(ddsketch_tests
    test_main.cpp
    test_mapping.cpp
    test_store.cpp
    test_sketch.cpp
    test_sharded.cpp
    test_decay.cpp)

target_link_libraries(ddsketch_tests PRIVATE ddsketch)
target_compile_options(ddsketch_tests PRIVATE -pthread)
target_link_libraries(ddsketch_tests PRIVATE Threads::Threads)

add_test(NAME ddsketch_contract_tests COMMAND ddsketch_tests)
