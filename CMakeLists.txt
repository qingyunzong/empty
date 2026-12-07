cmake_minimum_required(VERSION 3.16)
project(ps_d26045c2fb CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(usns_idmap INTERFACE)
target_include_directories(usns_idmap INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(usns_idmap INTERFACE -Wall -Wextra -Wpedantic)
endif()

enable_testing()
add_executable(test_idmap tests/test_idmap.cpp)
target_link_libraries(test_idmap PRIVATE usns_idmap)
add_test(NAME idmap_tests COMMAND test_idmap)
