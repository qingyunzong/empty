cmake_minimum_required(VERSION 3.16)
project(ps_c34dcae50c CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(LVE_BUILD_TESTS "Build LVE tests" ON)

add_library(lve_core STATIC
  src/crc32.cpp
  src/crash_hooks.cpp
  src/file_util.cpp
  src/active_bitmap.cpp
  src/bitmap_store.cpp
  src/log_segment.cpp
  src/meta_journal.cpp
  src/crash_reconciler.cpp
  src/large_value_engine.cpp
)

target_include_directories(lve_core PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_compile_features(lve_core PUBLIC cxx_std_20)

find_package(Threads REQUIRED)
target_link_libraries(lve_core PUBLIC Threads::Threads)

if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" OR CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
  target_compile_options(lve_core PRIVATE
    -Wall -Wextra -Wpedantic -Wshadow -Wconversion
  )
endif()

enable_testing()

if(LVE_BUILD_TESTS)
  function(add_lve_test test_name source_file)
    add_executable(${test_name} ${source_file})
    target_link_libraries(${test_name} PRIVATE lve_core)
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" OR CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
      target_compile_options(${test_name} PRIVATE
        -Wall -Wextra -Wpedantic -Wshadow -Wconversion
      )
    endif()
    add_test(NAME ${test_name} COMMAND ${test_name})
    set_tests_properties(${test_name} PROPERTIES
      ENVIRONMENT "LVE_TEST_ROOT=${CMAKE_BINARY_DIR}/test-root"
      WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
    )
  endfunction()

  add_lve_test(lve_test_generation_barrier tests/test_generation_barrier.cpp)
  add_lve_test(lve_test_bitmap tests/test_bitmap.cpp)
  add_lve_test(lve_test_engine_race tests/test_engine_race.cpp)
  add_lve_test(lve_test_power_loss tests/test_power_loss.cpp)

  set_tests_properties(lve_test_power_loss PROPERTIES TIMEOUT 180)
endif()
