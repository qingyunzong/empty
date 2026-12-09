cmake_minimum_required(VERSION 3.16)
project(ps_8375135b79 CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

find_package(Threads REQUIRED)

add_library(gsb_wal STATIC
    src/wal_batch_kernel.cpp
)
target_include_directories(gsb_wal PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_link_libraries(gsb_wal PUBLIC Threads::Threads)
target_compile_options(gsb_wal PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Wshadow
)

enable_testing()

add_executable(wal_tests
    tests/wal_tests.cpp
)
target_link_libraries(wal_tests PRIVATE gsb_wal)
target_compile_options(wal_tests PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Wshadow
)

add_executable(wal_stress
    tools/wal_stress.cpp
)
target_link_libraries(wal_stress PRIVATE gsb_wal)
target_compile_options(wal_stress PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Wshadow
)

add_executable(wal_crash_test
    tests/wal_crash_test.cpp
)
target_link_libraries(wal_crash_test PRIVATE gsb_wal)
target_compile_options(wal_crash_test PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Wshadow
)

set(GSB_RUNTIME_TMP "$ENV{TMPDIR}")
if(GSB_RUNTIME_TMP STREQUAL "")
    set(GSB_RUNTIME_TMP "${CMAKE_BINARY_DIR}/tmp")
endif()
file(MAKE_DIRECTORY "${GSB_RUNTIME_TMP}/gsb-ctest")

add_test(NAME wal_unit
    COMMAND wal_tests
)
set_tests_properties(wal_unit PROPERTIES
    ENVIRONMENT "GSB_WAL_TMPDIR=${GSB_RUNTIME_TMP}/gsb-ctest"
    TIMEOUT 120
)

add_test(NAME wal_stress_smoke
    COMMAND wal_stress --quick
            --assert-latency
)
set_tests_properties(wal_stress_smoke PROPERTIES
    ENVIRONMENT "GSB_WAL_TMPDIR=${GSB_RUNTIME_TMP}/gsb-ctest"
    TIMEOUT 120
)

add_test(NAME wal_crash
    COMMAND wal_crash_test
)
set_tests_properties(wal_crash PROPERTIES
    ENVIRONMENT "GSB_WAL_TMPDIR=${GSB_RUNTIME_TMP}/gsb-ctest"
    TIMEOUT 60
)
