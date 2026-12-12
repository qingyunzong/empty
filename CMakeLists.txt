cmake_minimum_required(VERSION 3.20)
project(fwimg VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(GNUInstallDirs)

option(FWIMG_BUILD_TESTS "Build fwimg tests" ON)
option(FWIMG_BUILD_BENCHMARK "Build fwimg benchmark" ON)
option(FWIMG_ENABLE_SANITIZERS "Build with ASan and UBSan" OFF)

add_library(fwimg
  src/format.cpp
  src/parser.cpp
)
add_library(fwimg::fwimg ALIAS fwimg)

target_include_directories(fwimg PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>
)
target_compile_features(fwimg PUBLIC cxx_std_20)

if(MSVC)
  target_compile_options(fwimg PRIVATE /W4 /permissive-)
else()
  target_compile_options(fwimg PRIVATE -Wall -Wextra -Wpedantic -Wshadow)
  if(FWIMG_ENABLE_SANITIZERS)
    target_compile_options(fwimg PUBLIC -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(fwimg PUBLIC -fsanitize=address,undefined)
  endif()
endif()

if(FWIMG_BUILD_TESTS)
  enable_testing()
  add_executable(fwimg_tests tests/test_main.cpp)
  target_link_libraries(fwimg_tests PRIVATE fwimg::fwimg)
  if(MSVC)
    target_compile_options(fwimg_tests PRIVATE /W4 /permissive-)
  else()
    target_compile_options(fwimg_tests PRIVATE -Wall -Wextra -Wpedantic -Wshadow)
  endif()
  add_test(NAME fwimg_tests COMMAND fwimg_tests)
endif()

if(FWIMG_BUILD_BENCHMARK)
  add_executable(fwimg_benchmark benchmarks/benchmark.cpp)
  target_link_libraries(fwimg_benchmark PRIVATE fwimg::fwimg)
  if(FWIMG_BUILD_TESTS AND NOT FWIMG_ENABLE_SANITIZERS)
    add_test(NAME fwimg_benchmark_check COMMAND fwimg_benchmark --check)
  endif()
endif()

install(TARGETS fwimg
  EXPORT fwimgTargets
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(EXPORT fwimgTargets
  FILE fwimgTargets.cmake
  NAMESPACE fwimg::
  DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/fwimg
)
