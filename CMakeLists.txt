cmake_minimum_required(VERSION 3.16)
project(ps_b4a79a35d5 CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

add_library(wafl_engine STATIC src/wafl_engine.cpp)
target_include_directories(wafl_engine PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_options(wafl_engine PRIVATE -Wall -Wextra -Wpedantic -Wshadow)

add_executable(wafl_acceptance tests/acceptance.cpp)
target_link_libraries(wafl_acceptance PRIVATE wafl_engine)
target_compile_options(wafl_acceptance PRIVATE -Wall -Wextra -Wpedantic -Wshadow)

add_executable(wafl_unit_tests tests/unit_tests.cpp)
target_link_libraries(wafl_unit_tests PRIVATE wafl_engine)
target_compile_options(wafl_unit_tests PRIVATE -Wall -Wextra -Wpedantic -Wshadow)

enable_testing()
add_test(NAME wafl_acceptance COMMAND wafl_acceptance)
add_test(NAME wafl_unit_tests COMMAND wafl_unit_tests)
