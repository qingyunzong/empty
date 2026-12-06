cmake_minimum_required(VERSION 3.16)
project(coda_cml CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

add_library(coda_cml INTERFACE)
target_include_directories(coda_cml INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_compile_features(coda_cml INTERFACE cxx_std_17)
target_compile_options(coda_cml INTERFACE
    -Wall
    -Wextra
    -Wconversion
    -Werror
)

enable_testing()

add_executable(coda_cml_tests tests/cml_tests.cpp)
target_link_libraries(coda_cml_tests PRIVATE coda_cml)
target_compile_options(coda_cml_tests PRIVATE
    -Wall
    -Wextra
    -Wconversion
    -Werror
)

add_test(NAME coda_cml_tests COMMAND coda_cml_tests)

add_executable(coda_cml_example examples/basic_usage.cpp)
target_link_libraries(coda_cml_example PRIVATE coda_cml)
target_compile_options(coda_cml_example PRIVATE
    -Wall
    -Wextra
    -Wconversion
    -Werror
)
