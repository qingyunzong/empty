cmake_minimum_required(VERSION 3.16)
project(ps_1b6cf24c86 CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

enable_testing()

add_library(tbm_tidbitmap INTERFACE)
target_include_directories(tbm_tidbitmap INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_compile_features(tbm_tidbitmap INTERFACE cxx_std_17)

function(tbm_apply_strict_warnings target)
    target_compile_options(${target} PRIVATE
        -Wall
        -Wextra
        -Wconversion
        -Wshadow
        -Wpedantic
        -Werror
    )
endfunction()

add_executable(tbm_tests tests/test_tbm.cpp)
target_link_libraries(tbm_tests PRIVATE tbm_tidbitmap)
tbm_apply_strict_warnings(tbm_tests)
add_test(NAME tbm_unit_tests COMMAND tbm_tests)

add_executable(tbm_bench bench/tbm_bench.cpp)
target_link_libraries(tbm_bench PRIVATE tbm_tidbitmap)
tbm_apply_strict_warnings(tbm_bench)
add_test(NAME tbm_bench_smoke COMMAND tbm_bench)
