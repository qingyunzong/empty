cmake_minimum_required(VERSION 3.16)
project(ps_c9be191fc0 CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Debug CACHE STRING "Build type" FORCE)
endif()

add_library(cbor STATIC
    src/cbor.cpp
)
target_include_directories(cbor PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_compile_options(cbor PRIVATE
    -Wall
    -Wextra
    -Wconversion
    -Wpedantic
    -Werror
)

enable_testing()

add_executable(cbor_tests
    tests/test_cbor.cpp
)
target_link_libraries(cbor_tests PRIVATE cbor)
target_compile_options(cbor_tests PRIVATE
    -Wall
    -Wextra
    -Wconversion
    -Wpedantic
    -Werror
)

add_test(NAME cbor_tests COMMAND cbor_tests)
