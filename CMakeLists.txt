cmake_minimum_required(VERSION 3.16)
project(ps_efe919372b CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

add_library(ribbon_core INTERFACE)
target_include_directories(ribbon_core INTERFACE
  ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_options(ribbon_core INTERFACE
  -Wall
  -Wextra
  -Wconversion
  -Werror
  -Wpedantic)

add_executable(ribbon_tests tests/test_ribbon.cpp)
target_link_libraries(ribbon_tests PRIVATE ribbon_core)

add_executable(ribbon_bench bench/ribbon_bench.cpp)
target_link_libraries(ribbon_bench PRIVATE ribbon_core)

enable_testing()
add_test(NAME ribbon_core_tests COMMAND ribbon_tests)
