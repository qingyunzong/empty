cmake_minimum_required(VERSION 3.16)
project(constrained_decoding CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

add_library(cd_core INTERFACE)
target_include_directories(cd_core INTERFACE
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(cd_core INTERFACE -Wall -Wextra -Wpedantic -Wshadow)
endif()

enable_testing()
add_executable(cd_tests
  tests/test_main.cpp
  tests/test_pda.cpp
  tests/test_mask.cpp
  tests/test_rollback.cpp
  tests/test_e2e.cpp
)
target_link_libraries(cd_tests PRIVATE cd_core)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(cd_tests PRIVATE -Wall -Wextra -Wpedantic -Wshadow)
endif()
add_test(NAME constrained_decoding_tests COMMAND cd_tests)

add_executable(cd_demo examples/demo.cpp)
target_link_libraries(cd_demo PRIVATE cd_core)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(cd_demo PRIVATE -Wall -Wextra -Wpedantic -Wshadow)
endif()

add_executable(cd_benchmark examples/benchmark_mask.cpp)
target_link_libraries(cd_benchmark PRIVATE cd_core)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(cd_benchmark PRIVATE -Wall -Wextra -Wpedantic -Wshadow)
endif()
