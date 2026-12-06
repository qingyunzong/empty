cmake_minimum_required(VERSION 3.16)
project(ps_bd10f4a47b CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

add_library(vmig STATIC
    src/bitmap.cpp
    src/engine.cpp
    src/page_memory.cpp
    src/rate.cpp
    src/scheduler.cpp
    src/sha256.cpp
    src/throttle.cpp
    src/verify.cpp
    src/workload.cpp
)

target_include_directories(vmig PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_compile_options(vmig PRIVATE
    -Wall
    -Wextra
    -Wconversion
    -Wpedantic
    -Werror
)

find_package(Threads REQUIRED)
target_link_libraries(vmig PUBLIC Threads::Threads)

enable_testing()

add_executable(vmig_tests
    tests/migration_tests.cpp
)

target_link_libraries(vmig_tests PRIVATE vmig)

target_compile_options(vmig_tests PRIVATE
    -Wall
    -Wextra
    -Wconversion
    -Wpedantic
    -Werror
)

add_test(NAME vmig_hot_migration_tests COMMAND vmig_tests)
set_tests_properties(vmig_hot_migration_tests PROPERTIES TIMEOUT 60)

add_executable(vmig_example examples/basic_usage.cpp)
target_link_libraries(vmig_example PRIVATE vmig)
target_compile_options(vmig_example PRIVATE
    -Wall
    -Wextra
    -Wconversion
    -Wpedantic
    -Werror
)
