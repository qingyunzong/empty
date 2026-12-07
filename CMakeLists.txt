cmake_minimum_required(VERSION 3.16)
project(ps_c7aac5a294 CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(trill STATIC
    src/header.cpp
    src/nickname_allocator.cpp
    src/distribution_tree.cpp
    src/rbridge.cpp
)
target_include_directories(trill PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_options(trill PRIVATE -Wall -Wextra -Wpedantic -Werror)

enable_testing()
add_executable(trill_tests tests/test_trill.cpp)
target_link_libraries(trill_tests PRIVATE trill)
target_compile_options(trill_tests PRIVATE -Wall -Wextra -Wpedantic -Werror)
add_test(NAME trill_tests COMMAND trill_tests)
