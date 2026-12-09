cmake_minimum_required(VERSION 3.16)
project(md_verify LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(MDVERIFY_BUILD_TESTS "Build mdverify unit/fuzz/concurrency tests" ON)
option(MDVERIFY_BUILD_BENCH "Build mdverify bitmap scan benchmark" ON)
option(MDVERIFY_BUILD_EXAMPLES "Build mdverify example inspector" ON)
option(MDVERIFY_ASAN "Build tests with AddressSanitizer + UBSan" OFF)
option(MDVERIFY_TSAN "Build tests with ThreadSanitizer" OFF)

add_library(mdverify INTERFACE)
target_include_directories(mdverify INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)
target_compile_features(mdverify INTERFACE cxx_std_20)

# Embedded consumers compile the headers with exceptions/RTTI disabled. The
# library itself never throws; CLI/tests may still use their own facilities.
add_library(mdverify_hardened INTERFACE)
target_link_libraries(mdverify_hardened INTERFACE mdverify)
target_compile_options(mdverify_hardened INTERFACE
    -fno-exceptions -fno-rtti -Wall -Wextra -Wpedantic -Wshadow
    -Wconversion -Wsign-conversion)

find_package(Threads REQUIRED)

if(MDVERIFY_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
if(MDVERIFY_BUILD_BENCH)
    add_subdirectory(bench)
endif()
if(MDVERIFY_BUILD_EXAMPLES)
    add_subdirectory(examples)
endif()
