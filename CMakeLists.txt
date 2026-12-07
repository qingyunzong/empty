cmake_minimum_required(VERSION 3.16)
project(ps_48f897db3c CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

# Header-only C++17 RoPE kernel (standard library only).
add_library(rope INTERFACE)
add_library(rope::rope ALIAS rope)
target_include_directories(rope INTERFACE
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)
target_compile_features(rope INTERFACE cxx_std_17)

enable_testing()

add_executable(rope_tests tests/rope_tests.cpp)
target_link_libraries(rope_tests PRIVATE rope::rope)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(rope_tests PRIVATE -Wall -Wextra -Wpedantic)
endif()
add_test(NAME rope_tests COMMAND rope_tests)

add_executable(rope_demo examples/rope_demo.cpp)
target_link_libraries(rope_demo PRIVATE rope::rope)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(rope_demo PRIVATE -Wall -Wextra -Wpedantic)
endif()
add_test(NAME rope_demo COMMAND rope_demo)
