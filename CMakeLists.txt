cmake_minimum_required(VERSION 3.16)
project(ps_07170fb97f CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(blkmq INTERFACE)
target_include_directories(blkmq INTERFACE
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)
target_compile_features(blkmq INTERFACE cxx_std_17)
find_package(Threads REQUIRED)
target_link_libraries(blkmq INTERFACE Threads::Threads)

add_executable(blkmq_tests
  tests/main.cpp
  tests/test_sbitmap.cpp
  tests/test_elevator.cpp
  tests/test_topology.cpp
  tests/test_blockmq.cpp)
target_include_directories(blkmq_tests PRIVATE include tests)
target_compile_options(blkmq_tests PRIVATE
  -Wall -Wextra -Wconversion -Wsign-conversion -Wshadow -Werror)
target_link_libraries(blkmq_tests PRIVATE blkmq)

enable_testing()
add_test(NAME blkmq_tests COMMAND blkmq_tests)
