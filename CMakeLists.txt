cmake_minimum_required(VERSION 3.16)
project(ps_b9b7413b07 CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(dht STATIC
  src/hash.cpp
  src/layout.cpp
  src/brick.cpp
  src/dht.cpp
)
target_include_directories(dht PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_options(dht PRIVATE
  -Wall -Wextra -Wconversion -Wsign-conversion -pedantic -Werror
)

enable_testing()
add_subdirectory(tests)
