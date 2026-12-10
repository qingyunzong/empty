cmake_minimum_required(VERSION 3.20)
project(ps_da69565f7d VERSION 1.0.0 LANGUAGES CXX)

include(GNUInstallDirs)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

add_library(ikev2_core INTERFACE)
target_include_directories(ikev2_core INTERFACE
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
    "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>")
target_compile_features(ikev2_core INTERFACE cxx_std_20)

add_library(ikev2::core ALIAS ikev2_core)

option(IKEV2_BUILD_TESTS "Build IKEv2 library tests" ON)
option(IKEV2_BUILD_BENCHMARKS "Build IKEv2 decoder benchmark" ON)
option(IKEV2_ENABLE_SANITIZERS "Build with AddressSanitizer and UndefinedBehaviorSanitizer" OFF)

if(IKEV2_ENABLE_SANITIZERS)
    target_compile_options(ikev2_core INTERFACE
        -fsanitize=address,undefined
        -fno-omit-frame-pointer
        -fno-sanitize-recover=all)
    target_link_options(ikev2_core INTERFACE -fsanitize=address,undefined -fno-sanitize-recover=all)
endif()

if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" OR CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    target_compile_options(ikev2_core INTERFACE -Wall -Wextra -Wpedantic -Wshadow)
endif()

find_package(Threads REQUIRED)

enable_testing()

if(IKEV2_BUILD_TESTS)
    add_executable(ikev2_tests tests/test_ikev2.cpp)
    target_link_libraries(ikev2_tests PRIVATE ikev2::core Threads::Threads)
    add_test(NAME ikev2_tests COMMAND ikev2_tests)

    add_executable(ikev2_fuzz_regression tests/fuzz_regression.cpp)
    target_link_libraries(ikev2_fuzz_regression PRIVATE ikev2::core Threads::Threads)
    add_test(NAME ikev2_fuzz_regression COMMAND ikev2_fuzz_regression)

    set_tests_properties(ikev2_tests ikev2_fuzz_regression PROPERTIES TIMEOUT 180)
    if(IKEV2_ENABLE_SANITIZERS)
        set_tests_properties(ikev2_tests ikev2_fuzz_regression PROPERTIES
            ENVIRONMENT "ASAN_OPTIONS=detect_leaks=0:halt_on_error=1:abort_on_error=1;UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1")
    endif()
endif()

if(IKEV2_BUILD_BENCHMARKS)
    add_executable(ikev2_bench benchmarks/bench_decode.cpp)
    target_link_libraries(ikev2_bench PRIVATE ikev2::core Threads::Threads)
endif()

add_executable(ikev2_example examples/basic_usage.cpp)
target_link_libraries(ikev2_example PRIVATE ikev2::core Threads::Threads)
install(TARGETS ikev2_core EXPORT IkeV2Targets)
install(DIRECTORY include/ikev2 DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}")
install(EXPORT IkeV2Targets NAMESPACE ikev2:: DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/IkeV2")

include(CMakePackageConfigHelpers)
configure_package_config_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/IkeV2Config.cmake.in"
    "${CMAKE_CURRENT_BINARY_DIR}/IkeV2Config.cmake"
    INSTALL_DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/IkeV2")
write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/IkeV2ConfigVersion.cmake"
    VERSION "${PROJECT_VERSION}"
    COMPATIBILITY AnyNewerVersion)
install(FILES
    "${CMAKE_CURRENT_BINARY_DIR}/IkeV2Config.cmake"
    "${CMAKE_CURRENT_BINARY_DIR}/IkeV2ConfigVersion.cmake"
    DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/IkeV2")
