cmake_minimum_required(VERSION 3.20)
project(gpi_graph_property_index VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
    set_property(CACHE CMAKE_BUILD_TYPE PROPERTY STRINGS Release Debug RelWithDebInfo MinSizeRel)
endif()

option(GPI_BUILD_TESTS "Build GPI tests" ON)
option(GPI_BUILD_BENCHMARK "Build GPI benchmark" ON)
option(GPI_BUILD_EXAMPLES "Build GPI examples" ON)
option(GPI_WERROR "Treat warnings as errors" OFF)
option(GPI_NATIVE_OPTIMIZATIONS "Add -march=native for the build machine" OFF)

find_package(Threads REQUIRED)

add_library(gpi STATIC
    src/coding.cpp
    src/wal.cpp
    src/snapshot.cpp
    src/graph_property_index.cpp
)
add_library(gpi::gpi ALIAS gpi)

target_include_directories(gpi PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_link_libraries(gpi PUBLIC Threads::Threads)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gpi PRIVATE
        -Wall
        -Wextra
        -Wpedantic
        -Wshadow
        -Wconversion
        -Wsign-conversion
    )
    if(GPI_WERROR)
        target_compile_options(gpi PRIVATE -Werror)
    endif()
endif()

if(GPI_NATIVE_OPTIMIZATIONS AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gpi PRIVATE -march=native)
endif()

if(GPI_BUILD_TESTS)
    enable_testing()

    add_executable(gpi_unit_tests
        tests/test_graph_index.cpp
    )
    target_link_libraries(gpi_unit_tests PRIVATE gpi)
    target_compile_options(gpi_unit_tests PRIVATE
        -Wall -Wextra -Wpedantic -Wshadow
    )
    add_test(NAME gpi_unit COMMAND gpi_unit_tests)

    add_executable(gpi_crash_test
        tests/crash_recovery_test.cpp
    )
    target_link_libraries(gpi_crash_test PRIVATE gpi)
    target_compile_options(gpi_crash_test PRIVATE
        -Wall -Wextra -Wpedantic -Wshadow
    )
    add_test(NAME gpi_crash_recovery COMMAND gpi_crash_test)
endif()

if(GPI_BUILD_BENCHMARK)
    add_executable(gpi_bench
        bench/bench.cpp
    )
    target_link_libraries(gpi_bench PRIVATE gpi)
    target_compile_options(gpi_bench PRIVATE
        -O3
        -Wall
        -Wextra
        -Wpedantic
    )
endif()

if(GPI_BUILD_EXAMPLES)
    add_executable(gpi_basic_example
        examples/basic.cpp
    )
    target_link_libraries(gpi_basic_example PRIVATE gpi)
endif()

include(GNUInstallDirs)
install(TARGETS gpi
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
)
install(DIRECTORY include/gpi
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
)
