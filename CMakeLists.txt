cmake_minimum_required(VERSION 3.16)
project(ps_596ffe4415 CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(hybrid_allocator
  src/avl_tree.cc
  src/bitmap_allocator.cc
  src/hybrid_allocator.cc
)
target_include_directories(hybrid_allocator PUBLIC include)
target_compile_options(hybrid_allocator PRIVATE
  -Wall -Wextra -Wconversion -Werror)

enable_testing()
add_executable(hybrid_allocator_tests tests/test_hybrid_allocator.cc)
target_link_libraries(hybrid_allocator_tests PRIVATE hybrid_allocator)
target_compile_options(hybrid_allocator_tests PRIVATE
  -Wall -Wextra -Wconversion -Werror)
add_test(NAME hybrid_allocator_tests COMMAND hybrid_allocator_tests)
