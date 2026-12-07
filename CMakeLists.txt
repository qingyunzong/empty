cmake_minimum_required(VERSION 3.16)
project(ps_38239d3950 CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

add_library(kquant STATIC
    src/q4_k.cpp
    src/q6_k.cpp
    src/q8_k.cpp)
target_include_directories(kquant PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_options(kquant PRIVATE -Wall -Wextra -Wpedantic)

enable_testing()
add_executable(kquant_tests tests/test_kquant.cpp)
target_link_libraries(kquant_tests PRIVATE kquant)
target_compile_options(kquant_tests PRIVATE -Wall -Wextra -Wpedantic)
add_test(NAME kquant_tests COMMAND kquant_tests)
