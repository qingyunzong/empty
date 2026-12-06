cmake_minimum_required(VERSION 3.16)
project(ps_7fdc196e41 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

find_package(Threads REQUIRED)

add_library(draid STATIC
    src/draid.cpp
)
target_include_directories(draid PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_link_libraries(draid PUBLIC Threads::Threads)
target_compile_options(draid PRIVATE
    -Wall
    -Wextra
    -Wconversion
    -Werror
)

add_executable(draid_tests
    tests/draid_tests.cpp
)
target_link_libraries(draid_tests PRIVATE draid)
target_compile_options(draid_tests PRIVATE
    -Wall
    -Wextra
    -Wconversion
    -Werror
)

enable_testing()
add_test(NAME draid_invariants_and_rebuild COMMAND draid_tests)
