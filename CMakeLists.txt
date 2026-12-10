cmake_minimum_required(VERSION 3.20)

project(psdb LANGUAGES CXX VERSION 0.1.0)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(PSDB_BUILD_TESTS "Build the test suite" ON)
option(PSDB_BUILD_TOOLS "Build the scanner and benchmark tools" ON)
option(PSDB_ENABLE_SANITIZERS "Build with AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
option(PSDB_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" OFF)

add_library(psdb
  src/bytes.cpp
  src/crc32c.cpp
  src/page.cpp
  src/fsp.cpp
  src/inode.cpp
  src/record.cpp
  src/index_page.cpp
  src/tablespace.cpp
  src/scanner.cpp
)

add_library(psdb::psdb ALIAS psdb)

target_include_directories(psdb
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
)

target_compile_features(psdb PUBLIC cxx_std_20)

if(MSVC)
  target_compile_options(psdb PRIVATE /W4)
  if(PSDB_WARNINGS_AS_ERRORS)
    target_compile_options(psdb PRIVATE /WX)
  endif()
else()
  target_compile_options(psdb PRIVATE -Wall -Wextra -Wpedantic -Wshadow)
  if(PSDB_WARNINGS_AS_ERRORS)
    target_compile_options(psdb PRIVATE -Werror)
  endif()
endif()

if(PSDB_ENABLE_SANITIZERS)
  if(MSVC)
    message(WARNING "PSDB_ENABLE_SANITIZERS is not supported by this MSVC configuration")
  else()
    target_compile_options(psdb PUBLIC -fsanitize=address,undefined -fno-omit-frame-pointer -g)
    target_link_options(psdb PUBLIC -fsanitize=address,undefined)
  endif()
endif()

if(PSDB_BUILD_TOOLS)
  add_executable(psdb_scan tools/scan.cpp)
  target_link_libraries(psdb_scan PRIVATE psdb::psdb)

  add_executable(psdb_bench tools/bench.cpp)
  target_link_libraries(psdb_bench PRIVATE psdb::psdb)
  target_include_directories(psdb_bench PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
endif()

if(PSDB_BUILD_TESTS)
  enable_testing()

  add_executable(psdb_tests tests/test_main.cpp)
  target_link_libraries(psdb_tests PRIVATE psdb::psdb)

  add_test(NAME psdb_tests COMMAND psdb_tests)

  add_test(
    NAME psdb_mutation
    COMMAND psdb_tests --mutation-bytes 0 --iterations 20000
  )
endif()
