cmake_minimum_required(VERSION 3.20)
project(ttlstore VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type" FORCE)
endif()

option(TTLSTORE_BUILD_TESTS "Build unit and stress tests" ON)
option(TTLSTORE_BUILD_BENCH "Build the million-entry purge benchmark" ON)

add_library(ttlstore
  src/segment.cpp
  src/disk.cpp
  src/store.cpp
)
add_library(ttlstore::ttlstore ALIAS ttlstore)

target_include_directories(ttlstore
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
  PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_compile_features(ttlstore PUBLIC cxx_std_20)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(ttlstore PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow)
endif()

find_package(Threads REQUIRED)
target_link_libraries(ttlstore PUBLIC Threads::Threads)

include(GNUInstallDirs)
install(TARGETS ttlstore EXPORT ttlstoreTargets
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(EXPORT ttlstoreTargets NAMESPACE ttlstore::
  DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/ttlstore
)

if(TTLSTORE_BUILD_TESTS)
  enable_testing()
  add_executable(ttlstore_tests tests/ttlstore_tests.cpp)
  target_link_libraries(ttlstore_tests PRIVATE ttlstore)
  add_test(NAME ttlstore_tests COMMAND ttlstore_tests)
  set_tests_properties(ttlstore_tests PROPERTIES TIMEOUT 300)
endif()

if(TTLSTORE_BUILD_BENCH)
  add_executable(ttlstore_bench bench/ttlstore_bench.cpp)
  target_link_libraries(ttlstore_bench PRIVATE ttlstore)
  add_test(NAME ttlstore_purge_bench COMMAND ttlstore_bench --entries 1000000 --max-purge-ms 50)
  set_tests_properties(ttlstore_purge_bench PROPERTIES TIMEOUT 300)
endif()
