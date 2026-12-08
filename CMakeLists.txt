cmake_minimum_required(VERSION 3.16)
project(dwarfline CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(DWARFLINE_SANITIZE "Build with ASan + UBSan (shift/overflow/bounds)" OFF)
option(DWARFLINE_FUZZER "Build the libFuzzer fuzz target" OFF)

add_library(dwarfline STATIC src/dwarfline.cpp)
target_include_directories(dwarfline PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)
target_compile_options(dwarfline PRIVATE -Wall -Wextra -Wpedantic)

enable_testing()

add_executable(dwarfline_test tests/dwarfline_test.cpp)
target_link_libraries(dwarfline_test PRIVATE dwarfline)
add_test(NAME dwarfline_test COMMAND dwarfline_test)

add_executable(dwarfline_bench bench/bench.cpp)
target_link_libraries(dwarfline_bench PRIVATE dwarfline)

add_executable(dwarfline_fuzz fuzz/fuzz_target.cpp)
target_link_libraries(dwarfline_fuzz PRIVATE dwarfline)

if(DWARFLINE_SANITIZE)
    set(san_flags
        -fsanitize=address,undefined
        -fno-sanitize-recover=all
        -fsanitize=shift,signed-integer-overflow,bounds,alignment,bool,enum)
    foreach(target dwarfline dwarfline_test dwarfline_bench dwarfline_fuzz)
        target_compile_options(${target} PRIVATE ${san_flags} -fno-omit-frame-pointer)
        target_link_options(${target} PRIVATE ${san_flags})
    endforeach()
endif()

if(DWARFLINE_FUZZER)
    target_compile_definitions(dwarfline_fuzz PRIVATE
        LIBFUZZER=1 FUZZING_BUILD_MODE_UNSAFE_FOR_PROCESSES=1)
    target_compile_options(dwarfline_fuzz PRIVATE -fsanitize=fuzzer)
    target_link_options(dwarfline_fuzz PRIVATE -fsanitize=fuzzer)
endif()
