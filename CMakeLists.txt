cmake_minimum_required(VERSION 3.16)
project(ps_0a38db04c0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(capnp_lite INTERFACE)
target_include_directories(capnp_lite INTERFACE
  ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_options(capnp_lite INTERFACE
  -Wall -Wextra -Wconversion -Werror)

enable_testing()

add_executable(capnp_lite_tests tests/test_capnp_lite.cpp)
target_link_libraries(capnp_lite_tests PRIVATE capnp_lite)

add_test(NAME capnp_lite_tests COMMAND capnp_lite_tests)
