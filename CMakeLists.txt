cmake_minimum_required(VERSION 3.16)
project(titan_blob_gc CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

# Strict warning profile required by the task: zero warnings must pass -Werror.
set(TITAN_WARNING_FLAGS
    -Wall
    -Wextra
    -Wconversion
    -Werror
    -Wshadow
    -Wsign-conversion
    -Wnon-virtual-dtor
    -Wold-style-cast)

add_library(titan STATIC
  src/status.cpp
  src/crc32c.cpp
  src/blob_index.cpp
  src/blob_file.cpp
  src/blob_manager.cpp
  src/snapshot.cpp
  src/lsm_store.cpp
  src/discard_stats.cpp
  src/gc_selector.cpp
  src/gc_engine.cpp
  src/titan_engine.cpp
)

target_include_directories(titan PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_compile_options(titan PRIVATE ${TITAN_WARNING_FLAGS})

option(TITAN_BUILD_TESTS "Build Titan unit and stress tests" ON)

if(TITAN_BUILD_TESTS)
  enable_testing()

  add_executable(titan_unit_tests
    tests/test_main.cpp
    tests/test_crc32c.cpp
    tests/test_blob_index.cpp
    tests/test_blob_file.cpp
    tests/test_selector.cpp
    tests/test_gc_protocol.cpp
  )
  target_link_libraries(titan_unit_tests PRIVATE titan pthread)
  target_compile_options(titan_unit_tests PRIVATE ${TITAN_WARNING_FLAGS})

  add_test(NAME titan_unit_tests COMMAND titan_unit_tests)

  add_executable(titan_stress tests/test_stress.cpp)
  target_link_libraries(titan_stress PRIVATE titan pthread)
  target_compile_options(titan_stress PRIVATE ${TITAN_WARNING_FLAGS})

  add_test(
    NAME titan_concurrent_gc_stress
    COMMAND titan_stress --quick
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
  )
  set_tests_properties(titan_concurrent_gc_stress PROPERTIES TIMEOUT 300)
endif()
