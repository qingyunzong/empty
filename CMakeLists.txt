cmake_minimum_required(VERSION 3.16)
project(sequence_barrier_wal CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(Threads REQUIRED)

add_library(sb_core INTERFACE)
target_include_directories(sb_core INTERFACE
    "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_compile_features(sb_core INTERFACE cxx_std_20)

add_library(sb_warnings INTERFACE)
target_compile_options(sb_warnings INTERFACE
    $<$<COMPILE_LANGUAGE:CXX>:-Wall>
    $<$<COMPILE_LANGUAGE:CXX>:-Wextra>
    $<$<COMPILE_LANGUAGE:CXX>:-Wpedantic>)

option(SB_BUILD_TESTS "Build Sequence Barrier and WAL tests" ON)

if(SB_BUILD_TESTS)
    enable_testing()

    function(add_sb_test target source)
        add_executable("${target}" "${source}")
        target_link_libraries("${target}" PRIVATE sb_core sb_warnings Threads::Threads)
        add_test(NAME "${target}" COMMAND "${target}")
    endfunction()

    add_sb_test(test_sequence_barrier tests/test_sequence_barrier.cpp)
    add_sb_test(test_wal_codec tests/test_wal_codec.cpp)
    add_sb_test(test_wal_replay tests/test_wal_replay.cpp)
    add_sb_test(test_engine_concurrency tests/test_engine_concurrency.cpp)
endif()

add_executable(sb_demo examples/basic_usage.cpp)
target_link_libraries(sb_demo PRIVATE sb_core sb_warnings Threads::Threads)
