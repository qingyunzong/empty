cmake_minimum_required(VERSION 3.16)
project(ps_7bdaa347aa CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(MACHOCHAIN_BUILD_TESTS "Build machochain test suite" ON)

# Zero third-party dependencies: the library is pure C++17.
add_library(machochain STATIC
    src/chain_starts.cpp
    src/export_trie.cpp
    src/loader.cpp
)

target_include_directories(machochain PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)

# The task mandates the strict warning set; warnings are errors for both the
# library and the tests so the code stays conversion-clean.
set(MACHOCHAIN_STRICT_FLAGS
    -Wall
    -Wextra
    -Wconversion
    -Werror
)

target_compile_options(machochain PRIVATE ${MACHOCHAIN_STRICT_FLAGS})

# Consumer-side usage example (also a compile check of the public headers).
add_executable(mc_demo examples/demo.cpp)
target_link_libraries(mc_demo PRIVATE machochain)
target_compile_options(mc_demo PRIVATE ${MACHOCHAIN_STRICT_FLAGS})

if(MACHOCHAIN_BUILD_TESTS)
    enable_testing()

    add_executable(mc_tests
        tests/test_main.cpp
        tests/test_chain_codec.cpp
        tests/test_export_trie.cpp
        tests/test_loader.cpp
    )

    target_link_libraries(mc_tests PRIVATE machochain)
    target_include_directories(mc_tests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/tests
    )
    target_compile_options(mc_tests PRIVATE ${MACHOCHAIN_STRICT_FLAGS})

    add_test(NAME mc_all COMMAND mc_tests)
    add_test(NAME mc_chain_codec COMMAND mc_tests chain)
    add_test(NAME mc_export_trie COMMAND mc_tests trie)
    add_test(NAME mc_loader COMMAND mc_tests loader)
endif()
