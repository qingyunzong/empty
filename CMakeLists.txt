cmake_minimum_required(VERSION 3.16)
project(ps_ed6bd3fdc0 CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(Threads REQUIRED)

add_library(wal_index src/wal_index.cpp)
target_include_directories(wal_index PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(wal_index PUBLIC Threads::Threads)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(wal_index PRIVATE -Wall -Wextra -Wpedantic -Wshadow)
endif()

add_executable(wal_index_tests tests/wal_index_test.cpp)
target_link_libraries(wal_index_tests PRIVATE wal_index)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(wal_index_tests PRIVATE -Wall -Wextra -Wpedantic -Wshadow)
endif()

enable_testing()
add_test(NAME wal_index_kernel COMMAND wal_index_tests)
