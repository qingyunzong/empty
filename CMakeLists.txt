cmake_minimum_required(VERSION 3.16)
project(ps_de02adeea9 CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(DMSNAP_BUILD_TESTS "Build dm-snapshot engine tests" ON)

add_library(dm_snapshot STATIC
    src/byte_device.cpp
    src/exception_store.cpp
    src/snapshot.cpp
)
target_include_directories(dm_snapshot PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_compile_options(dm_snapshot PRIVATE
    -Wall -Wextra -Wpedantic -Wshadow
)

find_package(Threads REQUIRED)

if(DMSNAP_BUILD_TESTS)
    enable_testing()

    add_executable(dm_snapshot_tests
        tests/minitest_main.cpp
        tests/test_helpers.cpp
        tests/test_devices.cpp
        tests/test_exception_store.cpp
        tests/test_snapshot.cpp
        tests/test_multi_snapshot.cpp
        tests/test_merge.cpp
        tests/test_crash_recovery.cpp
    )
    target_include_directories(dm_snapshot_tests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/tests
        ${CMAKE_CURRENT_SOURCE_DIR}/include
    )
    target_link_libraries(dm_snapshot_tests PRIVATE
        dm_snapshot
        Threads::Threads
    )
    target_compile_options(dm_snapshot_tests PRIVATE
        -Wall -Wextra -Wpedantic -Wshadow
    )

    add_test(NAME dm_snapshot_engine_tests
             COMMAND dm_snapshot_tests)
endif()
