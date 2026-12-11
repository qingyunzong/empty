cmake_minimum_required(VERSION 3.16)
project(irig106_ch10 VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(irig106_ch10 INTERFACE)
add_library(irig106::ch10 ALIAS irig106_ch10)
target_include_directories(
  irig106_ch10
  INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>)
target_compile_features(irig106_ch10 INTERFACE cxx_std_20)

option(CH10_BUILD_TESTS "Build the Chapter 10 codec tests" ON)
option(CH10_BUILD_BENCHMARKS "Build the Chapter 10 benchmark" ON)
option(CH10_BUILD_TOOLS "Build the Chapter 10 dump tool" ON)
option(CH10_ENABLE_SANITIZERS "Enable ASan/UBSan for tests" OFF)

if(CH10_ENABLE_SANITIZERS)
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
  add_link_options(-fsanitize=address,undefined)
endif()

if(CH10_BUILD_TESTS)
  find_package(Threads REQUIRED)
  enable_testing()
  add_executable(ch10_tests tests/test_ch10.cpp)
  target_link_libraries(ch10_tests PRIVATE irig106_ch10 Threads::Threads)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(
      ch10_tests PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow)
  endif()
  add_test(NAME ch10_tests COMMAND ch10_tests)
endif()

if(CH10_BUILD_BENCHMARKS)
  add_executable(ch10_bench benchmarks/bench_ch10.cpp)
  target_link_libraries(ch10_bench PRIVATE irig106_ch10)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(ch10_bench PRIVATE -O3 -DNDEBUG)
  endif()
endif()

if(CH10_BUILD_TOOLS)
  add_executable(ch10_dump tools/ch10_dump.cpp)
  target_link_libraries(ch10_dump PRIVATE irig106_ch10)
endif()

include(GNUInstallDirs)
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(TARGETS irig106_ch10 EXPORT irig106_ch10Targets)
install(
  EXPORT irig106_ch10Targets
  NAMESPACE irig106::
  DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/irig106_ch10)
