cmake_minimum_required(VERSION 3.16)
project(ps_ef9af0bbbc LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

add_library(sstable_core STATIC
  src/byte_utils.cpp
  src/block.cpp
  src/footer.cpp
  src/separator.cpp
  src/table.cpp
)

target_include_directories(sstable_core PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_compile_features(sstable_core PUBLIC cxx_std_17)
target_compile_options(sstable_core PRIVATE
  -Wall
  -Wextra
  -Wconversion
  -Werror
)

add_executable(sstable_tests
  tests/sstable_tests.cpp
)
target_link_libraries(sstable_tests PRIVATE sstable_core)
target_compile_options(sstable_tests PRIVATE
  -Wall
  -Wextra
  -Wconversion
  -Werror
)

enable_testing()
add_test(NAME sstable_tests COMMAND sstable_tests)
