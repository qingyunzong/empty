cmake_minimum_required(VERSION 3.16)
project(ps_69d39a1a68 CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_compile_options(-Wall -Wextra -Wconversion -Werror)

add_library(hot_page src/hot_page.cpp)
target_include_directories(hot_page PUBLIC include)

find_package(Threads REQUIRED)

enable_testing()
add_executable(hot_page_test tests/hot_page_test.cpp)
target_link_libraries(hot_page_test PRIVATE hot_page Threads::Threads)
add_test(NAME hot_page_test COMMAND hot_page_test)
