cmake_minimum_required(VERSION 3.16)
project(ps_255353333c CXX)
set(CMAKE_CXX_STANDARD 17)

add_library(topo_comm INTERFACE)
target_include_directories(topo_comm INTERFACE
    ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_features(topo_comm INTERFACE cxx_std_17)

add_executable(topo_comm_tests tests/topo_comm_tests.cpp)
target_link_libraries(topo_comm_tests PRIVATE topo_comm)
target_compile_options(topo_comm_tests PRIVATE
    -Wall -Wextra -Wconversion -Werror)

enable_testing()
add_test(NAME topo_comm_tests COMMAND topo_comm_tests)
