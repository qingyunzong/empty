cmake_minimum_required(VERSION 3.16)

project(sqlite3_recovery VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(SQLITE_RECOVERY_BUILD_TESTS "Build recovery tests and benchmarks" ON)
option(SQLITE_RECOVERY_ASAN "Enable AddressSanitizer for tests" OFF)

add_library(sqlite3_recovery
    src/diagnostic.cpp
    src/varint.cpp
    src/record.cpp
    src/page.cpp
    src/database.cpp
    src/btree.cpp
)
add_library(sqlite3_recovery::sqlite3_recovery ALIAS sqlite3_recovery)

target_include_directories(sqlite3_recovery
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
)

target_compile_features(sqlite3_recovery PUBLIC cxx_std_20)

if(MSVC)
    target_compile_options(sqlite3_recovery PRIVATE /W4 /permissive-)
else()
    target_compile_options(sqlite3_recovery PRIVATE -Wall -Wextra -Wpedantic)
    target_link_libraries(sqlite3_recovery PRIVATE pthread)
endif()

if(SQLITE_RECOVERY_ASAN AND NOT MSVC)
    target_compile_options(sqlite3_recovery PUBLIC -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(sqlite3_recovery PUBLIC -fsanitize=address,undefined)
endif()

if(SQLITE_RECOVERY_BUILD_TESTS)
    enable_testing()

    add_executable(sqlite3_recovery_tests
        tests/test_recovery.cpp
    )
    target_link_libraries(sqlite3_recovery_tests PRIVATE sqlite3_recovery)
    target_compile_features(sqlite3_recovery_tests PRIVATE cxx_std_20)
    if(NOT MSVC)
        target_compile_options(sqlite3_recovery_tests PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if(SQLITE_RECOVERY_ASAN AND NOT MSVC)
        target_compile_options(sqlite3_recovery_tests PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(sqlite3_recovery_tests PRIVATE -fsanitize=address,undefined)
    endif()
    add_test(NAME sqlite3_recovery_tests COMMAND sqlite3_recovery_tests)

    add_executable(sqlite3_recovery_bench
        bench/bench_scan.cpp
    )
    target_link_libraries(sqlite3_recovery_bench PRIVATE sqlite3_recovery)
    target_include_directories(sqlite3_recovery_bench PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    target_compile_features(sqlite3_recovery_bench PRIVATE cxx_std_20)
    if(SQLITE_RECOVERY_ASAN AND NOT MSVC)
        target_compile_options(sqlite3_recovery_bench PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(sqlite3_recovery_bench PRIVATE -fsanitize=address,undefined)
    endif()

    add_test(NAME sqlite3_recovery_bench_100mb
        COMMAND sqlite3_recovery_bench --size-mib 100 --require-ms 200
    )
    set_tests_properties(sqlite3_recovery_bench_100mb PROPERTIES LABELS "performance")

    add_executable(sqlite3_recovery_fuzz
        tests/fuzz_mutation.cpp
    )
    target_link_libraries(sqlite3_recovery_fuzz PRIVATE sqlite3_recovery)
    target_compile_features(sqlite3_recovery_fuzz PRIVATE cxx_std_20)
    if(SQLITE_RECOVERY_ASAN AND NOT MSVC)
        target_compile_options(sqlite3_recovery_fuzz PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(sqlite3_recovery_fuzz PRIVATE -fsanitize=address,undefined)
    endif()
    add_test(NAME sqlite3_recovery_fuzz
        COMMAND sqlite3_recovery_fuzz --iterations 1500 --seed 0x5eed
    )
endif()

include(GNUInstallDirs)
install(TARGETS sqlite3_recovery
    EXPORT sqlite3_recoveryTargets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(EXPORT sqlite3_recoveryTargets
    NAMESPACE sqlite3_recovery::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/sqlite3_recovery
)
