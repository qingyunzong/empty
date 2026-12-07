cmake_minimum_required(VERSION 3.16)
project(ps_b75efb917c CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

add_executable(fsm_tree_test fsm/test_fsm_tree.cpp)
target_include_directories(fsm_tree_test PRIVATE fsm)
target_compile_options(fsm_tree_test PRIVATE -Wall -Wextra -Wpedantic)

enable_testing()
add_test(NAME fsm_tree_test COMMAND fsm_tree_test)
