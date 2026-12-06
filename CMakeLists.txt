cmake_minimum_required(VERSION 3.16)
project(ps_ba498e8202 CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(segment_v2
    src/short_key_index.cpp
    src/zone_map.cpp
    src/segment.cpp
)
target_include_directories(segment_v2 PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_compile_options(segment_v2 PRIVATE
    -Wall -Wextra -Wconversion -Werror
)

enable_testing()
add_executable(segment_v2_tests
    tests/test_main.cpp
    tests/test_row_ranges.cpp
    tests/test_short_key.cpp
    tests/test_short_key_fuzz.cpp
    tests/test_zone_map.cpp
    tests/test_segment.cpp
)
target_include_directories(segment_v2_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/tests
)
target_link_libraries(segment_v2_tests PRIVATE segment_v2)
target_compile_options(segment_v2_tests PRIVATE
    -Wall -Wextra -Wconversion -Werror
)
add_test(NAME segment_v2_tests COMMAND segment_v2_tests)
