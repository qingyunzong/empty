cmake_minimum_required(VERSION 3.16)
project(atomwal LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

option(ATOMWAL_BUILD_TESTS "Build atomwal test binaries" ON)
option(ATOMWAL_BUILD_EXAMPLES "Build atomwal examples" ON)
option(ATOMWAL_SANITIZE "Build with AddressSanitizer + UndefinedBehaviorSanitizer" OFF)
option(ATOMWAL_WERROR "Treat compiler warnings as errors" OFF)

# Header-only embeddable library target.
add_library(atomwal INTERFACE)
add_library(atomwal::atomwal ALIAS atomwal)
target_include_directories(
  atomwal INTERFACE
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>)
target_compile_features(atomwal INTERFACE cxx_std_20)

if(ATOMWAL_SANITIZE)
  target_compile_options(
    atomwal INTERFACE
    -fsanitize=address,undefined
    -fno-omit-frame-pointer
    -fno-sanitize-recover=all)
  target_link_options(atomwal INTERFACE -fsanitize=address,undefined)
endif()

# Strict warning baseline for all in-tree consumers.
add_library(atomwal_warnings INTERFACE)
target_compile_options(
  atomwal_warnings INTERFACE
  -Wall
  -Wextra
  -Wpedantic
  -Wshadow
  -Wno-unused-parameter)
if(ATOMWAL_WERROR)
  target_compile_options(atomwal_warnings INTERFACE -Werror)
endif()

if(ATOMWAL_BUILD_TESTS)
  enable_testing()

  function(add_atomwal_test name source)
    add_executable(${name} ${source})
    target_link_libraries(${name} PRIVATE atomwal atomwal_warnings)
    add_test(
      NAME ${name}
      COMMAND ${name}
      WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
    set_tests_properties(${name} PROPERTIES TIMEOUT 600)
    if(ATOMWAL_SANITIZE)
      set_tests_properties(
        ${name} PROPERTIES ENVIRONMENT
        "ASAN_OPTIONS=detect_leaks=0:halt_on_error=1:abort_on_error=1:color=never;UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1:color=never")
    endif()
  endfunction()

  add_atomwal_test(test_codec tests/test_codec.cpp)
  add_atomwal_test(test_format tests/test_format.cpp)
  add_atomwal_test(test_recovery tests/test_recovery.cpp)
  add_atomwal_test(test_crash_sweep tests/test_crash_sweep.cpp)
  add_atomwal_test(test_real_crash tests/test_real_crash.cpp)
endif()

if(ATOMWAL_BUILD_EXAMPLES)
  add_executable(wal_demo examples/wal_demo.cpp)
  target_link_libraries(wal_demo PRIVATE atomwal atomwal_warnings)
  add_test(
    NAME wal_demo
    COMMAND wal_demo
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
  set_tests_properties(wal_demo PROPERTIES TIMEOUT 120)
  if(ATOMWAL_SANITIZE)
    set_tests_properties(
      wal_demo PROPERTIES ENVIRONMENT
      "ASAN_OPTIONS=detect_leaks=0:halt_on_error=1:abort_on_error=1:color=never;UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1:color=never")
  endif()
endif()

include(GNUInstallDirs)
install(
  DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/include/atomwal
  DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
  FILES_MATCHING PATTERN "*.hpp")
install(TARGETS atomwal EXPORT atomwalTargets)
install(EXPORT atomwalTargets
        NAMESPACE atomwal::
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/atomwal)
