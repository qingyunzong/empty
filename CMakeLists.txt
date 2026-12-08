cmake_minimum_required(VERSION 3.16)
project(ps_240d33612e CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(su_core STATIC
    src/audit.cpp
    src/soft_updates.cpp
)
target_include_directories(su_core PUBLIC src)
if (CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(su_core PRIVATE -Wall -Wextra -Wpedantic)
endif()

add_executable(su_tests tests/test_softupdates.cpp)
target_link_libraries(su_tests PRIVATE su_core)

add_executable(su_demo examples/demo.cpp)
target_link_libraries(su_demo PRIVATE su_core)

enable_testing()
add_test(NAME soft_updates_tests COMMAND su_tests)
