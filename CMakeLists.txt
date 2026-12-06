cmake_minimum_required(VERSION 3.16)
project(ps_384c7fe577 CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(CHENEY_GC_BUILD_TESTS "Build the Cheney GC test suite" ON)

# Header-only embeddable library target.  Strict warnings propagate to all
# consumers (including the test binary).
add_library(cheney_gc INTERFACE)
target_include_directories(cheney_gc INTERFACE
    "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_compile_features(cheney_gc INTERFACE cxx_std_17)
target_compile_options(cheney_gc INTERFACE
    -Wall -Wextra -Wconversion -Werror -Wpedantic)

if(CHENEY_GC_BUILD_TESTS)
    enable_testing()
    add_executable(gc_tests tests/test_gc.cpp)
    target_link_libraries(gc_tests PRIVATE cheney_gc)
    add_test(NAME cheney_gc_tests COMMAND gc_tests)

    add_executable(gc_stress tests/stress_gc.cpp)
    target_link_libraries(gc_stress PRIVATE cheney_gc)
    add_test(NAME cheney_gc_stress COMMAND gc_stress)

    add_executable(gc_example examples/basic_usage.cpp)
    target_link_libraries(gc_example PRIVATE cheney_gc)
endif()
