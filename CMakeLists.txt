cmake_minimum_required(VERSION 3.20)
project(pppoe_parser LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

# Header-only, embeddable library target.
add_library(pppoe_parser INTERFACE)
target_include_directories(pppoe_parser INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)
target_compile_features(pppoe_parser INTERFACE cxx_std_20)

option(PPPOE_ENABLE_SANITIZERS "Build tests with ASan + UBSan" OFF)

function(pppoe_add_test name source)
    add_executable(${name} ${source})
    target_link_libraries(${name} PRIVATE pppoe_parser)
    target_include_directories(${name} PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    target_compile_options(${name} PRIVATE -Wall -Wextra -Wpedantic)
    if(PPPOE_ENABLE_SANITIZERS)
        target_compile_options(${name} PRIVATE
            -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(${name} PRIVATE
            -fsanitize=address,undefined)
    endif()
    add_test(NAME ${name} COMMAND ${name})
endfunction()

enable_testing()
pppoe_add_test(test_parser tests/test_parser.cpp)
pppoe_add_test(test_concurrency tests/test_concurrency.cpp)
pppoe_add_test(test_fuzz tests/test_fuzz.cpp)

add_executable(bench_pps benchmarks/bench_pps.cpp)
target_link_libraries(bench_pps PRIVATE pppoe_parser)
target_include_directories(bench_pps PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/tests)
target_compile_options(bench_pps PRIVATE -Wall -Wextra -Wpedantic)

add_executable(parse_frame examples/parse_frame.cpp)
target_link_libraries(parse_frame PRIVATE pppoe_parser)
target_compile_options(parse_frame PRIVATE -Wall -Wextra -Wpedantic)
