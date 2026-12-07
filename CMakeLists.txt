cmake_minimum_required(VERSION 3.16)
project(ps_6339c0b510 CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(hpcc INTERFACE)
target_include_directories(hpcc INTERFACE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/sim)
target_compile_features(hpcc INTERFACE cxx_std_17)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    add_compile_options(-Wall -Wextra -Wpedantic -Wshadow -Wconversion)
endif()

enable_testing()

add_executable(hpcc_tests tests/test_hpcc.cpp)
target_link_libraries(hpcc_tests PRIVATE hpcc)
add_test(NAME hpcc_tests COMMAND hpcc_tests)

add_executable(hpcc_demo sim/hpcc_demo.cpp)
target_link_libraries(hpcc_demo PRIVATE hpcc)
