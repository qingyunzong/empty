add_executable(skmap_tests
    main.cpp
    test_scatterlist.cpp
    test_maps.cpp
    test_engine.cpp
    test_backpressure.cpp
    test_lifecycle.cpp
    test_concurrency.cpp
    test_deadlock.cpp
)

target_link_libraries(skmap_tests PRIVATE skmap::skmap)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(skmap_tests PRIVATE
        -Wall
        -Wextra
        -Wconversion
        -Werror
    )
endif()

add_test(NAME skmap_tests COMMAND skmap_tests)

# Convenience target: build and run the suite.
add_custom_target(run_tests
    COMMAND ${CMAKE_CTEST_COMMAND} --output-on-failure
    DEPENDS skmap_tests
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
)
