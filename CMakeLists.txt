cmake_minimum_required(VERSION 3.20)
project(ps_5cb9324782 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    set(MANIFEST_KERNEL_BUILD_TESTS_DEFAULT ON)
else()
    set(MANIFEST_KERNEL_BUILD_TESTS_DEFAULT OFF)
endif()
option(MANIFEST_KERNEL_BUILD_TESTS "Build manifest kernel tests and fault harness"
       "${MANIFEST_KERNEL_BUILD_TESTS_DEFAULT}")

add_library(manifest_kernel STATIC
    src/crc32.cpp
    src/fault.cpp
    src/fs.cpp
    src/manifest.cpp
    src/pointer.cpp
    src/recovery.cpp
    src/reconciler.cpp
    src/manager.cpp
)

target_include_directories(manifest_kernel PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)
target_compile_options(manifest_kernel PRIVATE
    -Wall -Wextra -Wpedantic -Wshadow
)

find_package(Threads REQUIRED)
target_link_libraries(manifest_kernel PUBLIC Threads::Threads)

if(MANIFEST_KERNEL_BUILD_TESTS)
    enable_testing()

    add_executable(mk_core_tests tests/test_core.cpp)
    target_link_libraries(mk_core_tests PRIVATE manifest_kernel)
    target_compile_options(mk_core_tests PRIVATE
        -Wall -Wextra -Wpedantic -Wshadow
    )
    add_test(NAME manifest_core COMMAND mk_core_tests)
    set_tests_properties(manifest_core PROPERTIES TIMEOUT 180)

    add_executable(mk_stress tests/stress.cpp)
    target_link_libraries(mk_stress PRIVATE manifest_kernel)
    target_compile_options(mk_stress PRIVATE
        -Wall -Wextra -Wpedantic -Wshadow
    )
    add_test(NAME manifest_stress_smoke
        COMMAND mk_stress --rounds 20 --files 300 --ops 200 --readers 2
    )
    set_tests_properties(manifest_stress_smoke PROPERTIES TIMEOUT 300)

    add_executable(mk_fault_harness tests/fault_harness.cpp)
    target_link_libraries(mk_fault_harness PRIVATE manifest_kernel)
    target_compile_options(mk_fault_harness PRIVATE
        -Wall -Wextra -Wpedantic -Wshadow
    )
    add_test(NAME manifest_fault_matrix
        COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/scripts/run_fault_matrix.sh
                $<TARGET_FILE:mk_fault_harness>
    )
    set_tests_properties(manifest_fault_matrix PROPERTIES TIMEOUT 900)
endif()
