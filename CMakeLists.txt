cmake_minimum_required(VERSION 3.16)
project(ps_fa45984c44 CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

add_library(evtx_guard INTERFACE)
add_library(evtx_guard::evtx_guard ALIAS evtx_guard)
target_include_directories(evtx_guard INTERFACE
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>)

add_executable(evtx_verify tools/evtx_verify.cpp)
target_link_libraries(evtx_verify PRIVATE evtx_guard)
target_compile_options(evtx_verify PRIVATE -Wall -Wextra -Wpedantic)

add_executable(evtx_guard_tests tests/test_evtx_guard.cpp)
target_link_libraries(evtx_guard_tests PRIVATE evtx_guard)
target_include_directories(evtx_guard_tests PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/tests)
target_compile_options(evtx_guard_tests PRIVATE -Wall -Wextra -Wpedantic)

add_executable(evtx_guard_bench bench/bench.cpp)
target_link_libraries(evtx_guard_bench PRIVATE evtx_guard)
target_include_directories(evtx_guard_bench PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/tests)
target_compile_options(evtx_guard_bench PRIVATE -Wall -Wextra -Wpedantic)

enable_testing()
add_test(NAME evtx_guard_tests COMMAND evtx_guard_tests)

include(GNUInstallDirs)
install(TARGETS evtx_guard EXPORT evtx_guardTargets)
install(DIRECTORY include/
        DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(EXPORT evtx_guardTargets
        NAMESPACE evtx_guard::
        FILE evtx_guardTargets.cmake
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/evtx_guard)
