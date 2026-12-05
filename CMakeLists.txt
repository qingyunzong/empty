cmake_minimum_required(VERSION 3.16)
project(ps_2367beb7af CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(orc_rle2 STATIC
    src/orc_rle2.cpp
)
add_library(orc_rle2::orc_rle2 ALIAS orc_rle2)
target_include_directories(orc_rle2 PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_compile_options(orc_rle2 PRIVATE
    -Wall
    -Wextra
    -Wconversion
    -Werror
)

add_executable(test_orc_rle2
    tests/test_orc_rle2.cpp
)
target_link_libraries(test_orc_rle2 PRIVATE orc_rle2)
target_compile_options(test_orc_rle2 PRIVATE
    -Wall
    -Wextra
    -Wconversion
    -Werror
)

enable_testing()
add_test(NAME orc_rle2_tests COMMAND test_orc_rle2)
