cmake_minimum_required(VERSION 3.16)
project(scsiparse LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

add_library(scsiparse INTERFACE)
add_library(scsiparse::scsiparse ALIAS scsiparse)
target_include_directories(scsiparse INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>)
target_compile_features(scsiparse INTERFACE cxx_std_20)

option(SCSIPARSE_BUILD_TESTS "Build scsiparse unit tests" ON)
option(SCSIPARSE_BUILD_BENCHMARKS "Build scsiparse throughput benchmark" ON)

# Sanitizer instrumentation for the test binary. Values: none, asan, ubsan,
# tsan. ThreadSanitizer is mutually exclusive with the address sanitizer.
set(SCSIPARSE_SANITIZER "none" CACHE STRING "Sanitizer for tests")
set_property(CACHE SCSIPARSE_SANITIZER PROPERTY STRINGS none asan ubsan tsan)

if(SCSIPARSE_BUILD_TESTS)
    enable_testing()
    add_executable(scsiparse_tests tests/test_scsiparse.cpp)
    target_link_libraries(scsiparse_tests PRIVATE scsiparse::scsiparse)
    find_package(Threads REQUIRED)
    target_link_libraries(scsiparse_tests PRIVATE Threads::Threads)
    add_test(NAME scsiparse_tests COMMAND scsiparse_tests)

    if(SCSIPARSE_SANITIZER STREQUAL "asan")
        target_compile_options(scsiparse_tests PRIVATE
            -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(scsiparse_tests PRIVATE
            -fsanitize=address,undefined)
    elseif(SCSIPARSE_SANITIZER STREQUAL "ubsan")
        target_compile_options(scsiparse_tests PRIVATE
            -fsanitize=undefined -fno-omit-frame-pointer)
        target_link_options(scsiparse_tests PRIVATE -fsanitize=undefined)
    elseif(SCSIPARSE_SANITIZER STREQUAL "tsan")
        target_compile_options(scsiparse_tests PRIVATE
            -fsanitize=thread -fno-omit-frame-pointer)
        target_link_options(scsiparse_tests PRIVATE -fsanitize=thread)
    endif()
endif()

if(SCSIPARSE_BUILD_BENCHMARKS)
    add_executable(scsiparse_bench benchmarks/bench_scsiparse.cpp)
    target_link_libraries(scsiparse_bench PRIVATE scsiparse::scsiparse)
endif()

add_executable(scsiparse_example examples/example.cpp)
target_link_libraries(scsiparse_example PRIVATE scsiparse::scsiparse)
