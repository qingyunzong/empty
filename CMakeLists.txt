cmake_minimum_required(VERSION 3.16)
project(ps_11587b01cf CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

add_library(kfifo INTERFACE)
target_include_directories(kfifo INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)
target_compile_features(kfifo INTERFACE cxx_std_17)

# Strict warning contract required by the project: the whole library and its
# tests must build clean with -Wall -Wextra -Wconversion -Werror.
add_library(kfifo_warnings INTERFACE)
target_compile_options(kfifo_warnings INTERFACE
    -Wall -Wextra -Wconversion -Wsign-conversion -Werror)

find_package(Threads REQUIRED)

enable_testing()

add_executable(test_kfifo_bytes tests/test_kfifo_bytes.cpp)
target_link_libraries(test_kfifo_bytes PRIVATE kfifo kfifo_warnings)
add_test(NAME kfifo_bytes COMMAND test_kfifo_bytes)

add_executable(test_kfifo_record tests/test_kfifo_record.cpp)
target_link_libraries(test_kfifo_record PRIVATE kfifo kfifo_warnings)
add_test(NAME kfifo_record COMMAND test_kfifo_record)

add_executable(test_concurrency tests/test_concurrency.cpp)
target_link_libraries(test_concurrency PRIVATE kfifo kfifo_warnings
    Threads::Threads)
add_test(NAME kfifo_concurrency COMMAND test_concurrency)

add_executable(telemetry_demo examples/telemetry_demo.cpp)
target_link_libraries(telemetry_demo PRIVATE kfifo kfifo_warnings)
