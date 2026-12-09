cmake_minimum_required(VERSION 3.20)
project(lzh_verify LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(LZH_VERIFY_SANITIZE "Build with AddressSanitizer + UBSan" OFF)
option(LZH_VERIFY_FUZZ "Build the persistent fuzz target" OFF)

add_library(lzh_verify STATIC src/lzh_verify.cpp)
target_include_directories(lzh_verify PUBLIC
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>")
target_compile_options(lzh_verify PRIVATE
    -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wsign-conversion
    -fno-omit-frame-pointer)

if(LZH_VERIFY_SANITIZE)
    target_compile_options(lzh_verify PUBLIC
        -fsanitize=address,undefined -fno-sanitize-recover=all)
    target_link_options(lzh_verify PUBLIC -fsanitize=address,undefined)
endif()

enable_testing()

add_executable(lzh_verify_tests tests/test_lzh_verify.cpp)
target_link_libraries(lzh_verify_tests PRIVATE lzh_verify)
target_compile_options(lzh_verify_tests PRIVATE
    -Wall -Wextra -Wpedantic)
add_test(NAME lzh_verify_tests COMMAND lzh_verify_tests)

add_executable(lzh_verify_bench bench/bench_lzh_verify.cpp)
target_link_libraries(lzh_verify_bench PRIVATE lzh_verify)
target_compile_options(lzh_verify_bench PRIVATE -Wall -Wextra -Wpedantic)

if(LZH_VERIFY_FUZZ)
    add_executable(lzh_verify_fuzz fuzz/fuzz_lzh_verify.cpp)
    target_link_libraries(lzh_verify_fuzz PRIVATE lzh_verify)
    target_compile_options(lzh_verify_fuzz PRIVATE
        -Wall -Wextra -Wpedantic -g)
endif()
