cmake_minimum_required(VERSION 3.16)
project(ps_209cb4ddd0 CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

add_library(wasmval_core STATIC
  src/reader.cpp
  src/decoder.cpp
  src/validator.cpp
)

add_library(wasmval::core ALIAS wasmval_core)

target_include_directories(wasmval_core PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)
target_compile_features(wasmval_core PUBLIC cxx_std_17)
target_compile_options(wasmval_core PRIVATE
  -Wall
  -Wextra
  -Wconversion
  -Werror
)

enable_testing()

add_executable(wasmval_tests
  tests/test_validator.cpp
)
target_link_libraries(wasmval_tests PRIVATE wasmval_core)
target_compile_options(wasmval_tests PRIVATE
  -Wall
  -Wextra
  -Wconversion
  -Werror
)

add_test(
  NAME wasmval_unit
  COMMAND wasmval_tests
)

add_executable(wasmval_tool
  tools/wasmval.cpp
)
target_link_libraries(wasmval_tool PRIVATE wasmval_core)
target_compile_options(wasmval_tool PRIVATE
  -Wall
  -Wextra
  -Wconversion
  -Werror
)
