cmake_minimum_required(VERSION 3.16)
project(mldv2 CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

add_library(mldv2 STATIC
    src/codec.cpp
    src/engine.cpp
)

target_include_directories(mldv2 PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)

target_compile_options(mldv2 PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Wshadow
)

enable_testing()

add_executable(mldv2_tests tests/test_mldv2.cpp)
target_link_libraries(mldv2_tests PRIVATE mldv2)
target_compile_options(mldv2_tests PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Wshadow
)

add_test(NAME mldv2_tests COMMAND mldv2_tests)

option(MLDV2_BUILD_EXAMPLES "Build MLDv2 usage example" ON)
if(MLDV2_BUILD_EXAMPLES)
    add_executable(mldv2_demo examples/basic.cpp)
    target_link_libraries(mldv2_demo PRIVATE mldv2)
    target_compile_options(mldv2_demo PRIVATE -Wall -Wextra -Wpedantic)
endif()
