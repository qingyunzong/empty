cmake_minimum_required(VERSION 3.16)
project(flac_verify LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(flac_verify
    src/flac_verify.cpp
)
target_include_directories(flac_verify PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)
target_compile_options(flac_verify PRIVATE -Wall -Wextra -Wpedantic -Wshadow)

enable_testing()

add_executable(flac_verify_tests tests/test_flac_verify.cpp)
target_link_libraries(flac_verify_tests PRIVATE flac_verify)
target_compile_options(flac_verify_tests PRIVATE -Wall -Wextra -Wpedantic -Wshadow)
add_test(NAME flac_verify_tests COMMAND flac_verify_tests)

add_executable(flac_verify_bench bench/bench_flac_verify.cpp)
target_link_libraries(flac_verify_bench PRIVATE flac_verify)
target_compile_options(flac_verify_bench PRIVATE -Wall -Wextra -Wpedantic -Wshadow)
