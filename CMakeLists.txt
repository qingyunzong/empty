cmake_minimum_required(VERSION 3.16)
project(ps_4b5c7dc9d6 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

option(FGW_BUILD_TESTS "Build deterministic DES test suite" ON)
option(FGW_BUILD_EXAMPLES "Build DES demo executable" ON)

add_library(fgw_core STATIC
    src/scheduler.cpp
)
target_include_directories(fgw_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_compile_features(fgw_core PUBLIC cxx_std_17)
if(MSVC)
    target_compile_options(fgw_core PRIVATE /W4 /permissive-)
else()
    target_compile_options(fgw_core PRIVATE -Wall -Wextra -Wpedantic -Wshadow)
endif()

if(FGW_BUILD_TESTS)
    enable_testing()
    add_executable(fgw_tests tests/test_scheduler.cpp)
    target_link_libraries(fgw_tests PRIVATE fgw_core)
    target_compile_features(fgw_tests PRIVATE cxx_std_17)
    if(MSVC)
        target_compile_options(fgw_tests PRIVATE /W4 /permissive-)
    else()
        target_compile_options(fgw_tests PRIVATE -Wall -Wextra -Wpedantic -Wshadow)
    endif()
    add_test(NAME fgw_unit_tests COMMAND fgw_tests)
endif()

if(FGW_BUILD_EXAMPLES)
    add_executable(fgw_demo examples/des_demo.cpp)
    target_link_libraries(fgw_demo PRIVATE fgw_core)
    target_compile_features(fgw_demo PRIVATE cxx_std_17)
    if(MSVC)
        target_compile_options(fgw_demo PRIVATE /W4 /permissive-)
    else()
        target_compile_options(fgw_demo PRIVATE -Wall -Wextra -Wpedantic -Wshadow)
    endif()
    add_test(NAME fgw_demo_smoke COMMAND fgw_demo)
endif()
