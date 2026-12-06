cmake_minimum_required(VERSION 3.16)
project(ps_0681f4691b CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

# Strict, warning-free build for the delivered library and tests.
add_library(gc_satb STATIC
    src/gc.cpp
)
target_include_directories(gc_satb PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_compile_options(gc_satb PRIVATE
    -Wall
    -Wextra
    -Wconversion
    -Werror
)

add_executable(gc_tests
    tests/test_gc.cpp
)
target_link_libraries(gc_tests PRIVATE gc_satb)
target_compile_options(gc_tests PRIVATE
    -Wall
    -Wextra
    -Wconversion
    -Werror
)

add_executable(gc_quickstart
    examples/quickstart.cpp
)
target_link_libraries(gc_quickstart PRIVATE gc_satb)
target_compile_options(gc_quickstart PRIVATE
    -Wall
    -Wextra
    -Wconversion
    -Werror
)

enable_testing()
add_test(NAME gc_tests COMMAND gc_tests)
