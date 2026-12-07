cmake_minimum_required(VERSION 3.16)
project(ps_ece3935507 CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(Threads REQUIRED)

add_library(cmwq INTERFACE)
target_include_directories(cmwq INTERFACE
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)
target_compile_features(cmwq INTERFACE cxx_std_17)
target_link_libraries(cmwq INTERFACE Threads::Threads)

add_executable(test_cmwq tests/test_cmwq.cpp)
target_link_libraries(test_cmwq PRIVATE cmwq)
target_compile_options(test_cmwq PRIVATE
  -Wall -Wextra -Wconversion -Wsign-conversion -pedantic -Werror)

enable_testing()
add_test(NAME cmwq COMMAND test_cmwq)
