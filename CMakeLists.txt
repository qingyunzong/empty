cmake_minimum_required(VERSION 3.16)
project(ps_09c93f9e78 CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(hdr_histogram INTERFACE)
target_include_directories(hdr_histogram INTERFACE
    ${CMAKE_CURRENT_SOURCE_DIR}/include)

add_executable(hdr_histogram_tests tests/test_hdr_histogram.cpp)
target_link_libraries(hdr_histogram_tests PRIVATE hdr_histogram)
target_compile_options(hdr_histogram_tests PRIVATE
    -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion)

enable_testing()
add_test(NAME hdr_histogram_tests COMMAND hdr_histogram_tests)
