cmake_minimum_required(VERSION 3.16)
project(fat32core CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

add_library(fat32core STATIC
    src/lfn.cpp
    src/fat32.cpp
    src/repair.cpp
)
target_include_directories(fat32core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_compile_options(fat32core PRIVATE
    -Wall -Wextra -Wconversion -Werror
)

add_executable(fat32_tests tests/test_fat32.cpp)
target_link_libraries(fat32_tests PRIVATE fat32core)
target_compile_options(fat32_tests PRIVATE
    -Wall -Wextra -Wconversion -Werror
)

add_executable(fat32_cli app/fat32_cli.cpp)
target_link_libraries(fat32_cli PRIVATE fat32core)
target_compile_options(fat32_cli PRIVATE
    -Wall -Wextra -Wconversion -Werror
)

enable_testing()
add_test(NAME fat32_tests COMMAND fat32_tests)
