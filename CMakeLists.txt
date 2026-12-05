cmake_minimum_required(VERSION 3.16)
project(ps_77b18d3cbd CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(mdpool STATIC src/mdpool.cpp)
target_include_directories(mdpool PUBLIC include)
target_compile_options(
  mdpool PRIVATE -Wall -Wextra -Wconversion -Werror)

enable_testing()
add_executable(mdpool_tests tests/mdpool_tests.cpp)
target_link_libraries(mdpool_tests PRIVATE mdpool)
target_compile_options(
  mdpool_tests PRIVATE -Wall -Wextra -Wconversion -Werror)
add_test(NAME mdpool_tests COMMAND mdpool_tests)
