cmake_minimum_required(VERSION 3.16)
project(ps_146b17ac17 CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(lto_archive STATIC
    src/tape.cpp
    src/index_codec.cpp
    src/archive.cpp
)

target_include_directories(lto_archive PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_compile_options(lto_archive PRIVATE
    -Wall
    -Wextra
    -Wconversion
    -Werror
)

add_executable(lto_archive_tests
    tests/test_lto_archive.cpp
)

target_link_libraries(lto_archive_tests PRIVATE lto_archive)

target_compile_options(lto_archive_tests PRIVATE
    -Wall
    -Wextra
    -Wconversion
    -Werror
)

enable_testing()
add_test(NAME lto_archive_tests COMMAND lto_archive_tests)
