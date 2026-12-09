cmake_minimum_required(VERSION 3.20)
project(ps_01c2052261 CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

option(EBML_GUARD_BUILD_TESTS "Build ebml_guard unit tests" ON)
option(EBML_GUARD_BUILD_BENCH "Build ebml_guard benchmark" ON)

find_package(Threads REQUIRED)

include(GNUInstallDirs)

add_library(ebml_guard STATIC
    src/ebml_guard.cpp
)
add_library(ebmlguard::ebml_guard ALIAS ebml_guard)

target_include_directories(ebml_guard PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)
target_compile_features(ebml_guard PUBLIC cxx_std_20)
target_compile_options(ebml_guard PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Wshadow
)

install(TARGETS ebml_guard
    ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}"
)
install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/include/ebml_guard"
    DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}"
)

add_executable(ebml_guard_cli tools/ebml_guard_cli.cpp)
target_link_libraries(ebml_guard_cli PRIVATE ebml_guard)
target_compile_options(ebml_guard_cli PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Wshadow
)

if(EBML_GUARD_BUILD_TESTS)
    enable_testing()
    add_executable(test_ebml_guard tests/test_ebml_guard.cpp)
    target_link_libraries(test_ebml_guard
        PRIVATE ebml_guard Threads::Threads
    )
    target_compile_options(test_ebml_guard PRIVATE
        -Wall
        -Wextra
        -Wpedantic
        -Wshadow
    )
    add_test(NAME ebml_guard_unit COMMAND test_ebml_guard)
endif()

if(EBML_GUARD_BUILD_BENCH)
    add_executable(bench_ebml_guard bench/bench_scan.cpp)
    target_link_libraries(bench_ebml_guard PRIVATE ebml_guard)
    target_compile_options(bench_ebml_guard PRIVATE
        -Wall
        -Wextra
        -Wpedantic
        -Wshadow
        -O3
    )
endif()
