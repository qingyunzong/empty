cmake_minimum_required(VERSION 3.16)
project(ps_46d00004ad LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

add_library(sprintz STATIC
    src/sprintz.cpp
)
target_include_directories(sprintz PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_compile_options(sprintz PRIVATE
    -Wall
    -Wextra
    -Wpedantic
)

add_executable(sprintz_tests
    tests/test_sprintz.cpp
)
target_link_libraries(sprintz_tests PRIVATE sprintz)
target_compile_options(sprintz_tests PRIVATE
    -Wall
    -Wextra
    -Wpedantic
)

enable_testing()
add_test(NAME sprintz_tests COMMAND sprintz_tests)

option(SPRINTZ_BUILD_BENCH "Build Sprintz throughput benchmark" ON)
if(SPRINTZ_BUILD_BENCH)
    add_executable(sprintz_bench
        bench/sprintz_bench.cpp
    )
    target_link_libraries(sprintz_bench PRIVATE sprintz)
    target_compile_options(sprintz_bench PRIVATE
        -Wall
        -Wextra
        -Wpedantic
        -O2
    )
endif()
