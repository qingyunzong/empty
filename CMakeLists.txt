cmake_minimum_required(VERSION 3.16)
project(reliable_log CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(Threads REQUIRED)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

add_library(reliable_log STATIC src/reliable_log.cpp)
target_link_libraries(reliable_log PUBLIC Threads::Threads)
target_include_directories(reliable_log PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(reliable_log PRIVATE -Wall -Wextra -Wpedantic)
endif()

enable_testing()

add_executable(reliable_log_tests tests/reliable_log_tests.cpp)
target_link_libraries(reliable_log_tests PRIVATE reliable_log)
file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/tmp")
add_test(NAME reliable_log_tests COMMAND reliable_log_tests)
set_tests_properties(reliable_log_tests PROPERTIES
  ENVIRONMENT "TMPDIR=${CMAKE_BINARY_DIR}/tmp")

add_executable(reliable_log_bench bench/reliable_log_bench.cpp)
target_link_libraries(reliable_log_bench PRIVATE reliable_log)
