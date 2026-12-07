cmake_minimum_required(VERSION 3.16)
project(ramoops_recovery CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(ramoops_recovery
    src/recovery.cpp
)
target_include_directories(ramoops_recovery PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_compile_options(ramoops_recovery PRIVATE -Wall -Wextra -Wpedantic)

enable_testing()
add_executable(ramoops_recovery_test
    tests/recovery_test.cpp
)
target_link_libraries(ramoops_recovery_test PRIVATE ramoops_recovery)
target_compile_options(ramoops_recovery_test PRIVATE -Wall -Wextra -Wpedantic)
add_test(NAME ramoops_recovery_test COMMAND ramoops_recovery_test)
