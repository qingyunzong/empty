cmake_minimum_required(VERSION 3.16)
project(ps_fcf90487b3 CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(csalloc
    src/caching_allocator.cpp
    src/mock_backend.cpp
)
target_include_directories(csalloc PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_compile_options(csalloc PRIVATE
    -Wall
    -Wextra
    -Wconversion
    -Wsign-conversion
    -Wpedantic
    -Werror
)

enable_testing()
add_executable(test_csalloc tests/test_allocator.cpp)
target_link_libraries(test_csalloc PRIVATE csalloc pthread)
target_compile_options(test_csalloc PRIVATE
    -Wall
    -Wextra
    -Wconversion
    -Wsign-conversion
    -Wpedantic
    -Werror
)
add_test(NAME csalloc_test_suite COMMAND test_csalloc)

add_executable(embed_example examples/embed_example.cpp)
target_link_libraries(embed_example PRIVATE csalloc)
target_compile_options(embed_example PRIVATE
    -Wall
    -Wextra
    -Wconversion
    -Wsign-conversion
    -Wpedantic
    -Werror
)
