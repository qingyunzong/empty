cmake_minimum_required(VERSION 3.16)
project(ps_51017e071b CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

add_compile_options(-Wall -Wextra -Wpedantic -Wshadow -Wconversion)

add_library(yaffs2lite
    src/nand.cpp
    src/yaffs2.cpp
)
target_include_directories(yaffs2lite PUBLIC include)

enable_testing()
add_subdirectory(tests)
