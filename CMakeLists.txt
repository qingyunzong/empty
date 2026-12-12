cmake_minimum_required(VERSION 3.16)
project(ps_column_store VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

option(PS_COLUMN_STORE_BUILD_TESTS "Build column store tests" ON)
option(PS_COLUMN_STORE_BUILD_BENCHMARKS "Build column store benchmarks" ON)

add_library(ps_column_store STATIC
  src/store.cpp
  src/public_api.cpp
  src/ps_codec.cpp
  src/ps_frame.cpp
)

target_include_directories(ps_column_store PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)

target_compile_options(ps_column_store PRIVATE
  $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall -Wextra -Wpedantic -Wshadow>
  $<$<CONFIG:Release>:-O3 -DNDEBUG>
)

find_package(Threads REQUIRED)
target_link_libraries(ps_column_store PUBLIC Threads::Threads)

if(PS_COLUMN_STORE_BUILD_TESTS)
  enable_testing()
  add_executable(ps_column_store_tests
    tests/test_column_store.cpp
  )
  target_link_libraries(ps_column_store_tests PRIVATE ps_column_store)
  target_compile_options(ps_column_store_tests PRIVATE
    $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall -Wextra -Wpedantic -Wshadow>
  )
  add_test(NAME column_store_unit COMMAND ps_column_store_tests)

  add_executable(ps_crash_recovery_test tests/crash_recovery_test.cpp)
  target_link_libraries(ps_crash_recovery_test PRIVATE ps_column_store)
  target_compile_options(ps_crash_recovery_test PRIVATE
    $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall -Wextra -Wpedantic -Wshadow>
  )
  add_test(NAME column_store_kill_recovery COMMAND ps_crash_recovery_test)
  set_tests_properties(column_store_kill_recovery PROPERTIES TIMEOUT 60)
endif()

if(PS_COLUMN_STORE_BUILD_BENCHMARKS)
  add_executable(ps_query_benchmark bench/query_benchmark.cpp)
  target_link_libraries(ps_query_benchmark PRIVATE ps_column_store)
  target_compile_options(ps_query_benchmark PRIVATE
    $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall -Wextra -Wpedantic -O3>
  )
endif()

install(TARGETS ps_column_store
  ARCHIVE DESTINATION lib
  LIBRARY DESTINATION lib
  RUNTIME DESTINATION bin
)
install(DIRECTORY include/ps_column_store DESTINATION include)
