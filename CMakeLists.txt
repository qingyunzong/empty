cmake_minimum_required(VERSION 3.16)
project(smbios_verify LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

option(SMBIOS_VERIFY_BUILD_TESTS "Build unit and robustness tests" ON)
option(SMBIOS_VERIFY_BUILD_BENCHMARKS "Build throughput benchmark" ON)
option(SMBIOS_VERIFY_NATIVE_ARCH "Tune benchmark for this CPU (-march=native)" OFF)

# Sanitizer selection for the test target. Values: off (default),
# address, undefined, thread.
set(SMBIOS_VERIFY_SANITIZER "off" CACHE STRING
    "Sanitizer for tests: off|address|undefined|thread")
set_property(CACHE SMBIOS_VERIFY_SANITIZER PROPERTY STRINGS
             off address undefined thread)

add_library(smbios_verify INTERFACE)
add_library(smbios_verify::smbios_verify ALIAS smbios_verify)
target_include_directories(smbios_verify INTERFACE
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>")
target_compile_features(smbios_verify INTERFACE cxx_std_20)

if(MSVC)
    target_compile_options(smbios_verify INTERFACE /W4 /permissive-)
else()
    target_compile_options(smbios_verify INTERFACE
        -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wsign-conversion)
    # GCC's value-range analysis emits speculative -Warray-bounds /
    # -Wstringop-overflow warnings when the bounded byte-load helpers are
    # inlined into callers using fixed-size entry-point arrays. Every access
    # is preceded by an explicit length guard and is proven safe under
    # ASan/UBSan; silence only these two diagnostics, keeping the rest of the
    # strict warning set intact.
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        target_compile_options(smbios_verify INTERFACE
            -Wno-array-bounds -Wno-stringop-overflow)
    endif()
endif()

if(SMBIOS_VERIFY_BUILD_TESTS)
    enable_testing()
    add_executable(smbios_verify_tests tests/test_smbios_verify.cpp)
    target_link_libraries(smbios_verify_tests PRIVATE smbios_verify)
    target_include_directories(smbios_verify_tests PRIVATE tests)

    if(NOT MSVC AND NOT SMBIOS_VERIFY_SANITIZER STREQUAL "off")
        if(SMBIOS_VERIFY_SANITIZER STREQUAL "address")
            set(sanitizer_flags -fsanitize=address,undefined
                                -fno-sanitize-recover=all)
        elseif(SMBIOS_VERIFY_SANITIZER STREQUAL "undefined")
            set(sanitizer_flags -fsanitize=undefined
                                -fno-sanitize-recover=all)
        elseif(SMBIOS_VERIFY_SANITIZER STREQUAL "thread")
            set(sanitizer_flags -fsanitize=thread)
        endif()
        target_compile_options(smbios_verify_tests PRIVATE ${sanitizer_flags})
        target_link_options(smbios_verify_tests PRIVATE ${sanitizer_flags})
    endif()

    add_test(NAME smbios_verify_tests COMMAND smbios_verify_tests)
endif()

if(SMBIOS_VERIFY_BUILD_BENCHMARKS)
    add_executable(smbios_verify_benchmark benchmarks/bench_smbios_verify.cpp)
    target_link_libraries(smbios_verify_benchmark PRIVATE smbios_verify)
    target_include_directories(smbios_verify_benchmark PRIVATE tests)
    if(NOT MSVC)
        target_compile_options(smbios_verify_benchmark PRIVATE -O3)
        if(SMBIOS_VERIFY_NATIVE_ARCH)
            target_compile_options(smbios_verify_benchmark PRIVATE -march=native)
        endif()
        include(CheckIPOSupported)
        check_ipo_supported(RESULT ipo_supported)
        if(ipo_supported)
            set_property(TARGET smbios_verify_benchmark
                         PROPERTY INTERPROCEDURAL_OPTIMIZATION ON)
        endif()
    endif()
endif()
