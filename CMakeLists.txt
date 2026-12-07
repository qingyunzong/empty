cmake_minimum_required(VERSION 3.16)
project(ftrace_merge LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(ftrace_merge src/ftrace_merge.cpp)
target_include_directories(
    ftrace_merge
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>)
target_compile_features(ftrace_merge PUBLIC cxx_std_17)

if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(ftrace_merge PRIVATE -Wall -Wextra -Wpedantic)
endif()

option(FTRACE_MERGE_BUILD_TESTS "Build the self-contained test suite" ON)
if(FTRACE_MERGE_BUILD_TESTS)
    enable_testing()
    add_executable(ftrace_merge_tests tests/test_ftrace_merge.cpp)
    target_link_libraries(ftrace_merge_tests PRIVATE ftrace_merge)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
        target_compile_options(ftrace_merge_tests PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    add_test(NAME ftrace_merge_tests COMMAND ftrace_merge_tests)
endif()
