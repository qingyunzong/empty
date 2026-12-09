cmake_minimum_required(VERSION 3.16)
project(ps_3621715114 CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

option(PS_BUILD_TESTS "Build persistence kernel tests and benchmarks" ON)
option(PS_ENABLE_TSAN "Build with ThreadSanitizer" OFF)

find_package(Threads REQUIRED)

if(PS_ENABLE_TSAN)
    add_compile_options(-fsanitize=thread -fno-omit-frame-pointer -g -O1)
    add_link_options(-fsanitize=thread)
endif()

add_library(ps_recovery STATIC
    src/file_io.cpp
    src/wal.cpp
    src/snapshot.cpp
    src/persistent_store.cpp
)

target_include_directories(ps_recovery PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)
target_compile_features(ps_recovery PUBLIC cxx_std_20)
target_link_libraries(ps_recovery PUBLIC Threads::Threads)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(ps_recovery PRIVATE
        -Wall -Wextra -Wpedantic -Wshadow -Wconversion
    )
endif()

add_executable(ps_basic_example examples/basic_example.cpp)
target_link_libraries(ps_basic_example PRIVATE ps_recovery)

if(PS_BUILD_TESTS)
    enable_testing()

    file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/test-tmp")
    set(PS_TEST_TMPDIR "${CMAKE_BINARY_DIR}/test-tmp")
    if(PS_ENABLE_TSAN)
        set(PS_TEST_ENVIRONMENT
            "TMPDIR=${PS_TEST_TMPDIR};PS_RECOVERY_LIMIT_MS=5000")
    else()
        set(PS_TEST_ENVIRONMENT "TMPDIR=${PS_TEST_TMPDIR}")
    endif()

    add_executable(ps_core_test tests/core_test.cpp)
    target_link_libraries(ps_core_test PRIVATE ps_recovery)

    add_executable(ps_concurrency_test tests/concurrency_test.cpp)
    target_link_libraries(ps_concurrency_test PRIVATE ps_recovery)

    add_executable(ps_power_cycle_test tests/power_cycle_test.cpp)
    target_link_libraries(ps_power_cycle_test PRIVATE ps_recovery)

    add_executable(ps_recovery_benchmark tests/recovery_benchmark.cpp)
    target_link_libraries(ps_recovery_benchmark PRIVATE ps_recovery)

    add_test(NAME ps_core COMMAND ps_core_test)
    add_test(NAME ps_concurrency COMMAND ps_concurrency_test)
    add_test(NAME ps_power_cycle COMMAND ps_power_cycle_test)
    add_test(NAME ps_recovery_quick COMMAND ps_recovery_benchmark --quick)
    add_test(NAME ps_recovery_delta_quick COMMAND ps_recovery_benchmark --quick --delta)

    set_tests_properties(ps_concurrency PROPERTIES TIMEOUT 300)
    set_tests_properties(ps_power_cycle PROPERTIES TIMEOUT 300)
    set_tests_properties(ps_recovery_quick PROPERTIES TIMEOUT 240)
    set_tests_properties(ps_recovery_delta_quick PROPERTIES TIMEOUT 240)

    foreach(test_name ps_core ps_concurrency ps_power_cycle ps_recovery_quick ps_recovery_delta_quick)
        set_tests_properties(${test_name} PROPERTIES
            ENVIRONMENT "${PS_TEST_ENVIRONMENT}"
            WORKING_DIRECTORY "${CMAKE_BINARY_DIR}"
        )
    endforeach()
endif()

include(GNUInstallDirs)
install(TARGETS ps_recovery
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)
install(DIRECTORY include/ps DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
