cmake_minimum_required(VERSION 3.16)
project(ps_fc68951441 CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(Threads REQUIRED)

add_executable(test_misra_gries tests/test_misra_gries.cpp)
target_include_directories(test_misra_gries PRIVATE include)
target_compile_options(test_misra_gries PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(test_misra_gries PRIVATE Threads::Threads)

add_executable(test_sliding_window tests/test_sliding_window.cpp)
target_include_directories(test_sliding_window PRIVATE include)
target_compile_options(test_sliding_window PRIVATE -Wall -Wextra -Wpedantic)

enable_testing()
add_test(NAME misra_gries COMMAND test_misra_gries)
add_test(NAME sliding_window COMMAND test_sliding_window)
