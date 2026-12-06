cmake_minimum_required(VERSION 3.16)
project(ps_20f15761b7 CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Debug CACHE STRING "Build type" FORCE)
endif()

find_package(Threads REQUIRED)

add_library(plasma_pool
  src/plasma_pool.cpp
)
target_include_directories(plasma_pool PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_compile_options(plasma_pool PRIVATE
  -Wall
  -Wextra
  -Wconversion
  -Werror
  -Wpedantic
)
target_link_libraries(plasma_pool PUBLIC Threads::Threads)

enable_testing()

add_executable(plasma_pool_tests
  tests/test_plasma_pool.cpp
)
target_link_libraries(plasma_pool_tests PRIVATE plasma_pool)
target_compile_options(plasma_pool_tests PRIVATE
  -Wall
  -Wextra
  -Wconversion
  -Werror
  -Wpedantic
)

add_test(NAME plasma_pool_tests COMMAND plasma_pool_tests)
