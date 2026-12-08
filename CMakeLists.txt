cmake_minimum_required(VERSION 3.16)
project(pe_safe LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(PE_SAFE_ASAN "Build with AddressSanitizer + UBSan" OFF)
option(PE_SAFE_TESTS "Build unit tests" ON)
option(PE_SAFE_FUZZ "Build the standalone mutation fuzzer" ON)
option(PE_SAFE_BENCH "Build the performance benchmark" ON)

add_library(pe_safe STATIC src/pe_safe.cpp)
target_include_directories(pe_safe PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)
target_compile_options(pe_safe PRIVATE -Wall -Wextra -Wpedantic)

if(PE_SAFE_ASAN)
    set(PE_SAFE_SANITIZER_FLAGS
        -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_compile_options(pe_safe PUBLIC ${PE_SAFE_SANITIZER_FLAGS})
    target_link_options(pe_safe PUBLIC ${PE_SAFE_SANITIZER_FLAGS})
endif()

if(PE_SAFE_TESTS)
    enable_testing()
    add_executable(pe_safe_tests tests/test_pe_safe.cpp)
    target_include_directories(pe_safe_tests PRIVATE tests)
    target_link_libraries(pe_safe_tests PRIVATE pe_safe)
    add_test(NAME pe_safe_tests COMMAND pe_safe_tests)
endif()

if(PE_SAFE_FUZZ)
    add_executable(pe_safe_fuzz fuzz/fuzz_pe_safe.cpp)
    target_include_directories(pe_safe_fuzz PRIVATE tests)
    target_link_libraries(pe_safe_fuzz PRIVATE pe_safe)
endif()

if(PE_SAFE_BENCH)
    add_executable(pe_safe_bench bench/bench_pe_safe.cpp)
    target_include_directories(pe_safe_bench PRIVATE tests)
    target_link_libraries(pe_safe_bench PRIVATE pe_safe)
endif()
