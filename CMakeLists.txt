cmake_minimum_required(VERSION 3.16)
project(ps_ad10510051 CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(profmerge STATIC
    src/folded_stack.cpp
    src/variance.cpp
    src/statistics.cpp
    src/profile_pipeline.cpp)
target_include_directories(profmerge PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(profmerge PRIVATE
        -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wsign-conversion)
endif()

enable_testing()
add_executable(profmerge_tests
    tests/test_main.cpp
    tests/test_tree.cpp
    tests/test_variance.cpp
    tests/test_statistics.cpp)
target_include_directories(profmerge_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/tests)
target_link_libraries(profmerge_tests PRIVATE profmerge)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(profmerge_tests PRIVATE
        -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wsign-conversion)
endif()

add_test(NAME profmerge_unit_tests COMMAND profmerge_tests)
