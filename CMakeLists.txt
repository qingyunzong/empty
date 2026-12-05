cmake_minimum_required(VERSION 3.16)
project(bit_sliced_index CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(bsi_core STATIC
    src/bitmap.cpp
    src/bit_sliced_index.cpp
)
target_include_directories(bsi_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_compile_options(bsi_core PRIVATE
    -Wall
    -Wextra
    -Wconversion
    -Werror
)

add_executable(test_bsi tests/test_bsi.cpp)
target_link_libraries(test_bsi PRIVATE bsi_core)
target_compile_options(test_bsi PRIVATE
    -Wall
    -Wextra
    -Wconversion
    -Werror
)

add_executable(bsi_quickstart examples/quickstart.cpp)
target_link_libraries(bsi_quickstart PRIVATE bsi_core)
target_compile_options(bsi_quickstart PRIVATE
    -Wall
    -Wextra
    -Wconversion
    -Werror
)

enable_testing()
add_test(NAME bsi_consistency_tests COMMAND test_bsi)
