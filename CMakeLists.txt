cmake_minimum_required(VERSION 3.16)
project(ps_2a70794157 CXX)

enable_testing()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

add_library(eevdf_core INTERFACE)
target_include_directories(eevdf_core INTERFACE
    ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_features(eevdf_core INTERFACE cxx_std_17)
target_compile_options(eevdf_core INTERFACE
    -Wall
    -Wextra
    -Wconversion
    -Werror)

add_executable(eevdf_tests tests/test_eevdf.cpp)
target_link_libraries(eevdf_tests PRIVATE eevdf_core)
add_test(NAME eevdf_tests COMMAND eevdf_tests)

add_executable(eevdf_demo examples/eevdf_demo.cpp)
target_link_libraries(eevdf_demo PRIVATE eevdf_core)
