cmake_minimum_required(VERSION 3.20)
project(f2fs_readonly_inspector LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(F2FSRO_BUILD_TESTS "Build F2FS readonly parser tests" ON)
option(F2FSRO_ASAN_UBSAN "Build with AddressSanitizer and UndefinedBehaviorSanitizer" OFF)

add_library(f2fs_readonly
    src/format.cpp
    src/parser.cpp
)
add_library(f2fsro::f2fs_readonly ALIAS f2fs_readonly)

target_include_directories(f2fs_readonly
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_compile_options(f2fs_readonly
    PRIVATE
        -Wall
        -Wextra
        -Wpedantic
        -Wconversion
        -Wsign-conversion
        -Wshadow
)

if(F2FSRO_ASAN_UBSAN)
    target_compile_options(f2fs_readonly PUBLIC
        -fsanitize=address,undefined
        -fno-omit-frame-pointer
        -fno-sanitize-recover=all
    )
    target_link_options(f2fs_readonly PUBLIC
        -fsanitize=address,undefined
    )
endif()

if(F2FSRO_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
