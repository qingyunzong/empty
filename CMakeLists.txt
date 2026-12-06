cmake_minimum_required(VERSION 3.16)
project(ps_f972f0a0ee CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Header-only embeddable library.
add_library(tsindex INTERFACE)
target_include_directories(tsindex INTERFACE
    "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_compile_features(tsindex INTERFACE cxx_std_17)

set(TSINDEX_WARNINGS
    -Wall
    -Wextra
    -Wconversion
    -Werror)

enable_testing()

add_executable(tsindex_tests tests/test_tsindex.cpp)
target_link_libraries(tsindex_tests PRIVATE tsindex)
target_compile_options(tsindex_tests PRIVATE ${TSINDEX_WARNINGS})
add_test(NAME tsindex_tests COMMAND tsindex_tests)

add_executable(tsindex_demo examples/demo.cpp)
target_link_libraries(tsindex_demo PRIVATE tsindex)
target_compile_options(tsindex_demo PRIVATE ${TSINDEX_WARNINGS})
