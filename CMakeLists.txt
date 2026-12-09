cmake_minimum_required(VERSION 3.16)
project(redolog_reader CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(redolog_reader STATIC src/redolog.cpp)
target_include_directories(redolog_reader PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_options(redolog_reader PRIVATE -Wall -Wextra -Wpedantic)

option(REDOLOG_BUILD_TESTS "Build redolog parser tests" ON)
if(REDOLOG_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
