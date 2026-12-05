cmake_minimum_required(VERSION 3.16)
project(ps_139d74e7e5 CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(lz4frame_core STATIC
    src/lz4frame.cpp
    src/lz4_block.cpp
)
target_include_directories(lz4frame_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_compile_options(lz4frame_core PRIVATE
    -Wall -Wextra -Wconversion -Werror
)

enable_testing()
add_subdirectory(tests)
