cmake_minimum_required(VERSION 3.16)
project(nf4_qlora_runtime LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

add_library(nf4_runtime STATIC
  src/nf4.cpp
)

target_include_directories(nf4_runtime PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_compile_features(nf4_runtime PUBLIC cxx_std_17)
target_compile_options(nf4_runtime PRIVATE
  -Wall
  -Wextra
  -Wconversion
  -Werror
)

add_executable(nf4_tests
  tests/test_nf4.cpp
)
target_link_libraries(nf4_tests PRIVATE nf4_runtime)
target_compile_options(nf4_tests PRIVATE
  -Wall
  -Wextra
  -Wconversion
  -Werror
)

enable_testing()
add_test(NAME nf4_tests COMMAND nf4_tests)

add_executable(nf4_report
  examples/nf4_report.cpp
)
target_link_libraries(nf4_report PRIVATE nf4_runtime)
target_compile_options(nf4_report PRIVATE
  -Wall
  -Wextra
  -Wconversion
  -Werror
)
