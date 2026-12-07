cmake_minimum_required(VERSION 3.16)
project(ps_6f35088077 CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

add_library(gvkernel STATIC
  src/gv_common.cpp
  src/gv_type.cpp
  src/gv_codec.cpp
  src/gv_validate.cpp
  src/gv_reader.cpp
)
target_include_directories(gvkernel PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_compile_features(gvkernel PUBLIC cxx_std_17)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(gvkernel PRIVATE -Wall -Wextra -Wpedantic -Wshadow)
endif()

enable_testing()

add_executable(gv_tests
  tests/main.cpp
  tests/test_type.cpp
  tests/test_codec.cpp
  tests/test_framing.cpp
  tests/test_accessor.cpp
  tests/test_malformed.cpp
)
target_link_libraries(gv_tests PRIVATE gvkernel)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(gv_tests PRIVATE -Wall -Wextra -Wpedantic -Wshadow)
endif()
add_test(NAME gv_tests COMMAND gv_tests)

add_executable(gv_demo examples/demo.cpp)
target_link_libraries(gv_demo PRIVATE gvkernel)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(gv_demo PRIVATE -Wall -Wextra -Wpedantic -Wshadow)
endif()
