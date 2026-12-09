cmake_minimum_required(VERSION 3.16)
project(enip_validator LANGUAGES CXX)

add_library(enip_validator INTERFACE)
add_library(enip::validator ALIAS enip_validator)

target_compile_features(enip_validator INTERFACE cxx_std_20)
target_include_directories(
    enip_validator
    INTERFACE
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
)

option(ENIP_BUILD_TESTS "Build ENIP parser tests" ON)
option(ENIP_BUILD_BENCHMARKS "Build ENIP parser benchmarks" ON)
option(ENIP_ENABLE_SANITIZERS "Enable sanitizers for tests" OFF)
option(ENIP_ENABLE_THREAD_SANITIZER "Enable ThreadSanitizer for tests" OFF)

if(ENIP_BUILD_TESTS)
    enable_testing()
    add_executable(enip_tests tests/enip_tests.cpp)
    target_link_libraries(enip_tests PRIVATE enip_validator)
    target_compile_options(
        enip_tests
        PRIVATE
            -Wall
            -Wextra
            -Wpedantic
            -Wconversion
            -Wsign-conversion
    )
    if(ENIP_ENABLE_SANITIZERS)
        target_compile_options(enip_tests PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(enip_tests PRIVATE -fsanitize=address,undefined)
    endif()
    if(ENIP_ENABLE_THREAD_SANITIZER)
        target_compile_options(enip_tests PRIVATE -fsanitize=thread -fno-omit-frame-pointer)
        target_link_options(enip_tests PRIVATE -fsanitize=thread)
    endif()
    add_test(NAME enip_tests COMMAND enip_tests)
    if(ENIP_ENABLE_SANITIZERS)
        set_tests_properties(enip_tests PROPERTIES ENVIRONMENT "ASAN_OPTIONS=detect_leaks=0")
    endif()
endif()

if(ENIP_BUILD_BENCHMARKS)
    add_executable(
        enip_benchmark
        benchmarks/enip_benchmark.cpp
        benchmarks/validation_workload.cpp
    )
    target_link_libraries(enip_benchmark PRIVATE enip_validator)
    target_compile_options(enip_benchmark PRIVATE -Wall -Wextra -Wpedantic)
endif()

include(GNUInstallDirs)

install(
    DIRECTORY include/enip
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
)

install(
    TARGETS enip_validator
    EXPORT enip_validator_targets
    INCLUDES DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
)

install(
    EXPORT enip_validator_targets
    FILE enip_validator_targets.cmake
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/enip_validator
)

install(
    FILES cmake/enip_validatorConfig.cmake
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/enip_validator
)
