cmake_minimum_required(VERSION 3.16)
project(metric_downsample_store LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

option(MD_BUILD_TESTS "Build Metric Downsample Store tests" ON)
option(MD_BUILD_BENCHMARK "Build Metric Downsample Store benchmark" ON)

find_package(Threads REQUIRED)

enable_testing()

add_library(metric_downsample
  src/crc32.cpp
  src/metric_catalog.cpp
  src/raw_segment.cpp
  src/rollup_file.cpp
  src/archive_log.cpp
  src/metric_store.cpp
)

add_library(metric_downsample::metric_downsample ALIAS metric_downsample)

target_include_directories(metric_downsample PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)

target_compile_features(metric_downsample PUBLIC cxx_std_20)
target_link_libraries(metric_downsample PUBLIC Threads::Threads)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(metric_downsample PRIVATE
    -Wall -Wextra -Wpedantic -Wconversion -Wshadow
  )
endif()

if(MD_ENABLE_CRASH_HOOKS)
  target_compile_definitions(metric_downsample PRIVATE MD_ENABLE_CRASH_HOOKS=1)
endif()

if(MD_BUILD_TESTS)
  add_executable(test_metric_store
    tests/test_metric_store.cpp
  )
  target_link_libraries(test_metric_store PRIVATE metric_downsample)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_metric_store PRIVATE -Wall -Wextra -Wpedantic -Wshadow)
  endif()
  add_test(NAME metric_store_basic COMMAND test_metric_store)
  set_tests_properties(metric_store_basic PROPERTIES
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
  )

  add_executable(test_crash_recovery
    tests/test_crash_recovery.cpp
  )
  target_link_libraries(test_crash_recovery PRIVATE metric_downsample)
  target_compile_definitions(metric_downsample PRIVATE MD_ENABLE_CRASH_HOOKS=1)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_crash_recovery PRIVATE -Wall -Wextra -Wpedantic -Wshadow)
  endif()
  add_test(NAME metric_store_crash_recovery COMMAND test_crash_recovery)
  set_tests_properties(metric_store_crash_recovery PROPERTIES
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
    TIMEOUT 120
  )

  add_executable(test_crash_stress
    tests/test_crash_stress.cpp
  )
  target_link_libraries(test_crash_stress PRIVATE metric_downsample)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_crash_stress PRIVATE -Wall -Wextra -Wpedantic -Wshadow)
  endif()
  add_test(NAME metric_store_crash_stress COMMAND test_crash_stress)
  set_tests_properties(metric_store_crash_stress PROPERTIES
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
    TIMEOUT 180
  )
endif()

if(MD_BUILD_BENCHMARK)
  add_executable(bench_metric_store
    bench/bench_metric_store.cpp
  )
  target_link_libraries(bench_metric_store PRIVATE metric_downsample)
  target_include_directories(bench_metric_store PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
  )
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(bench_metric_store PRIVATE -Wall -Wextra -Wpedantic -Wshadow)
  endif()
  add_test(NAME metric_store_performance
    COMMAND bench_metric_store --points 1000000 --threads 8
  )
  set_tests_properties(metric_store_performance PROPERTIES
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
    TIMEOUT 180
  )
endif()

include(GNUInstallDirs)

install(TARGETS metric_downsample
  EXPORT metric_downsampleTargets
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)

install(DIRECTORY include/metric_downsample
  DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
  FILES_MATCHING PATTERN "*.hpp"
)

install(EXPORT metric_downsampleTargets
  NAMESPACE metric_downsample::
  DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/metric_downsample
)
