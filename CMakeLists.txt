cmake_minimum_required(VERSION 3.16)
project(ps_7dfd53961f CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(meta_csum STATIC
    src/crc32c.cpp
    src/superblock.cpp
    src/codec.cpp
    src/faults.cpp
)
target_include_directories(meta_csum PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_compile_options(meta_csum PRIVATE
    -Wall -Wextra -Wconversion -Werror
)

enable_testing()
add_executable(meta_csum_tests
    tests/test_main.cpp
    tests/test_crc32c.cpp
    tests/test_endian.cpp
    tests/test_superblock.cpp
    tests/test_codec.cpp
    tests/test_faults.cpp
)
target_include_directories(meta_csum_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/tests
)
target_link_libraries(meta_csum_tests PRIVATE meta_csum)
target_compile_options(meta_csum_tests PRIVATE
    -Wall -Wextra -Wconversion -Werror
)
add_test(NAME meta_csum_tests COMMAND meta_csum_tests)
