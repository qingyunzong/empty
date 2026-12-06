cmake_minimum_required(VERSION 3.16)
project(ps_5d8179d9f6 CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

# Header-only, embeddable SP-GiST Point Quadtree engine (no external deps).
add_library(spgist_quadtree INTERFACE)
target_include_directories(spgist_quadtree INTERFACE
    ${CMAKE_CURRENT_SOURCE_DIR}/include)

set(SPGIST_STRICT_WARNINGS
    -Wall
    -Wextra
    -Wconversion
    -Werror
)

add_executable(spgist_tests tests/test_spgist.cpp)
target_link_libraries(spgist_tests PRIVATE spgist_quadtree)
target_compile_options(spgist_tests PRIVATE ${SPGIST_STRICT_WARNINGS})

add_executable(spgist_demo examples/demo.cpp)
target_link_libraries(spgist_demo PRIVATE spgist_quadtree)
target_compile_options(spgist_demo PRIVATE ${SPGIST_STRICT_WARNINGS})

enable_testing()
add_test(NAME spgist_tests COMMAND spgist_tests)
add_test(NAME spgist_demo COMMAND spgist_demo)
set_tests_properties(spgist_tests PROPERTIES TIMEOUT 120)
set_tests_properties(spgist_demo PROPERTIES TIMEOUT 30)
