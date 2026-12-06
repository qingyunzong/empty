cmake_minimum_required(VERSION 3.16)
project(ps_088431a868 CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

find_package(Threads REQUIRED)

add_library(bcache_core STATIC
    src/bcache.cpp
)
target_include_directories(bcache_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_compile_options(bcache_core PRIVATE
    -Wall
    -Wextra
    -Wconversion
    -Werror
)
target_link_libraries(bcache_core PUBLIC Threads::Threads)

enable_testing()

add_executable(bcache_tests
    tests/test_bcache.cpp
)
target_link_libraries(bcache_tests PRIVATE
    bcache_core
    Threads::Threads
)
target_compile_options(bcache_tests PRIVATE
    -Wall
    -Wextra
    -Wconversion
    -Werror
)

add_test(NAME bcache_unit_tests COMMAND bcache_tests)
