cmake_minimum_required(VERSION 3.16)
project(ps_c7aef732b7 CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

add_library(pnfs_layout_state STATIC
    src/layout_state_machine.cpp
)
target_include_directories(pnfs_layout_state PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_compile_features(pnfs_layout_state PUBLIC cxx_std_17)
target_compile_options(pnfs_layout_state PRIVATE
    -Wall
    -Wextra
    -Wconversion
    -Werror
)

add_executable(pnfs_layout_tests
    tests/layout_state_machine_test.cpp
)
target_link_libraries(pnfs_layout_tests PRIVATE pnfs_layout_state)
target_compile_features(pnfs_layout_tests PRIVATE cxx_std_17)
target_compile_options(pnfs_layout_tests PRIVATE
    -Wall
    -Wextra
    -Wconversion
    -Werror
)

enable_testing()
add_test(
    NAME pnfs_layout_state_tests
    COMMAND pnfs_layout_tests
)
