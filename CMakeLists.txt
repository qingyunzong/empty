cmake_minimum_required(VERSION 3.16)
project(ps_3611737ead CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(amqplite
    src/types.cpp
    src/frame.cpp
    src/routing.cpp
    src/broker.cpp)
target_include_directories(amqplite PUBLIC include)
target_compile_options(amqplite PRIVATE
    -Wall -Wextra -Wconversion -Werror -Wpedantic)

enable_testing()
add_subdirectory(tests)
