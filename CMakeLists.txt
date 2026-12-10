cmake_minimum_required(VERSION 3.25)
project(ubifs_validator VERSION 0.1.0 LANGUAGES CXX)

option(UBIFS_BUILD_TESTS "Build the validator test suite" ON)
option(UBIFS_BUILD_CLI "Build the ubifs-scan command line tool" ON)
option(UBIFS_BUILD_BENCHMARK "Build the single-core throughput benchmark" ON)
option(UBIFS_SANITIZE "Enable address and undefined-behaviour sanitizers" OFF)

add_library(ubifs_validator STATIC
    src/crc32.cpp
    src/source.cpp
    src/validator.cpp
)
add_library(ubifs::validator ALIAS ubifs_validator)

target_compile_features(ubifs_validator PUBLIC cxx_std_20)
target_include_directories(ubifs_validator
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
)

if(MSVC)
    target_compile_options(ubifs_validator PRIVATE /W4 /permissive-)
else()
    target_compile_options(ubifs_validator PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion)
endif()

if(UBIFS_SANITIZE)
    if(NOT MSVC)
        target_compile_options(ubifs_validator PUBLIC -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(ubifs_validator PUBLIC -fsanitize=address,undefined)
    endif()
endif()

if(UBIFS_BUILD_CLI)
    add_executable(ubifs-scan src/cli.cpp)
    target_link_libraries(ubifs-scan PRIVATE ubifs_validator)
endif()

if(UBIFS_BUILD_TESTS)
    enable_testing()
    add_executable(ubifs-tests tests/test_main.cpp tests/fixture.cpp)
    target_link_libraries(ubifs-tests PRIVATE ubifs_validator)
    target_include_directories(ubifs-tests PRIVATE tests)
    add_test(NAME ubifs-core COMMAND ubifs-tests)
endif()

if(UBIFS_BUILD_BENCHMARK)
    add_executable(ubifs-bench bench/bench.cpp bench/fixture.cpp)
    target_link_libraries(ubifs-bench PRIVATE ubifs_validator)
    target_include_directories(ubifs-bench PRIVATE bench)
endif()

include(GNUInstallDirs)
install(TARGETS ubifs_validator EXPORT ubifs-validator-targets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
)
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(EXPORT ubifs-validator-targets
    FILE ubifs-validator-targets.cmake
    NAMESPACE ubifs::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/ubifs-validator
)
