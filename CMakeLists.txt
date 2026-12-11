cmake_minimum_required(VERSION 3.16)
project(ps_483ea13092 CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

option(PSLOT_BUILD_TESTS "Build pslot tests" ON)
option(PSLOT_BUILD_BENCHMARKS "Build pslot benchmark" ON)
option(PSLOT_BUILD_TOOLS "Build pslot crash and verification tools" ON)

find_package(Threads REQUIRED)

add_library(pslot_core STATIC src/slot_database.cpp)
target_include_directories(pslot_core PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)
target_compile_definitions(pslot_core PUBLIC _GNU_SOURCE)
target_compile_options(pslot_core PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Wshadow
)
target_link_libraries(pslot_core PUBLIC Threads::Threads)

include(GNUInstallDirs)
install(TARGETS pslot_core ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
install(DIRECTORY include/pslot DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})

if(PSLOT_BUILD_TESTS)
    enable_testing()
    add_executable(pslot_tests tests/test_slot_database.cpp)
    target_link_libraries(pslot_tests PRIVATE pslot_core)
    target_compile_options(pslot_tests PRIVATE -Wall -Wextra -Wpedantic -Wshadow)
    add_test(NAME unit_tests COMMAND pslot_tests)
endif()

if(PSLOT_BUILD_BENCHMARKS)
    add_executable(pslot_benchmark benchmarks/bench_slot.cpp)
    target_link_libraries(pslot_benchmark PRIVATE pslot_core)
    target_compile_options(pslot_benchmark PRIVATE -Wall -Wextra -Wpedantic -Wshadow -O3)
endif()

if(PSLOT_BUILD_TOOLS)
    add_executable(pslot_crash_worker tools/crash_worker.cpp)
    target_link_libraries(pslot_crash_worker PRIVATE pslot_core)
    target_compile_options(pslot_crash_worker PRIVATE -Wall -Wextra -Wpedantic -Wshadow)

    add_executable(pslot_verify tools/verify_database.cpp)
    target_link_libraries(pslot_verify PRIVATE pslot_core)
    target_compile_options(pslot_verify PRIVATE -Wall -Wextra -Wpedantic -Wshadow)

    if(PSLOT_BUILD_TESTS)
        add_test(
            NAME crash_recovery
            COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tests/crash_recovery.sh
                    $<TARGET_FILE:pslot_crash_worker>
                    $<TARGET_FILE:pslot_verify>
            WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
        )
        set_tests_properties(crash_recovery PROPERTIES TIMEOUT 180)
    endif()
endif()
