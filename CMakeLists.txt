cmake_minimum_required(VERSION 3.16)
project(ps_c4d5f1f52f CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(jit_linear_scan STATIC src/linear_scan.cpp)
target_include_directories(jit_linear_scan PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_compile_options(jit_linear_scan PRIVATE
    -Wall -Wextra -Wconversion -Werror -pedantic)

add_executable(linear_scan_tests tests/test_linear_scan.cpp)
target_link_libraries(linear_scan_tests PRIVATE jit_linear_scan)
target_compile_options(linear_scan_tests PRIVATE
    -Wall -Wextra -Wconversion -Werror -pedantic)

enable_testing()
add_test(NAME linear_scan_tests COMMAND linear_scan_tests)
