cmake_minimum_required(VERSION 3.16)
project(ps_4d59203875 CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

add_compile_options(-Wall -Wextra -Wpedantic)

find_package(Threads REQUIRED)

add_library(ddsketch STATIC
    src/log_mapping.cpp
    src/dense_store.cpp
    src/ddsketch.cpp
    src/sharded_ddsketch.cpp
    src/decaying_window.cpp)

target_include_directories(ddsketch PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)

option(DDSKETCH_BUILD_TESTS "Build DDSketch verification tests" ON)
option(DDSKETCH_BUILD_EXAMPLES "Build DDSketch embedding example" ON)

if(DDSKETCH_BUILD_EXAMPLES)
    add_executable(metrics_demo examples/metrics_demo.cpp)
    target_link_libraries(metrics_demo PRIVATE ddsketch Threads::Threads)
endif()

if(DDSKETCH_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
