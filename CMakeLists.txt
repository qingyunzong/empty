cmake_minimum_required(VERSION 3.16)
project(ps_adf1fc8f20 CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(hyper_clock_cache INTERFACE)
target_include_directories(hyper_clock_cache INTERFACE
    "${CMAKE_CURRENT_SOURCE_DIR}/include")

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    enable_testing()

    add_executable(hyper_clock_cache_tests
        tests/test_hyper_clock_cache.cpp)
    target_link_libraries(hyper_clock_cache_tests PRIVATE hyper_clock_cache)
    target_compile_options(hyper_clock_cache_tests PRIVATE
        -Wall
        -Wextra
        -Wconversion
        -Werror
        -Wpedantic)

    add_test(NAME hyper_clock_cache_tests
        COMMAND hyper_clock_cache_tests)

    find_package(Threads REQUIRED)
    target_link_libraries(hyper_clock_cache_tests PRIVATE Threads::Threads)
endif()
