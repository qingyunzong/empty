cmake_minimum_required(VERSION 3.16)
project(ps_57894824ee LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(core_dump STATIC src/core_dump.cpp)
target_include_directories(
  core_dump
  PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
         $<INSTALL_INTERFACE:include>)
target_compile_features(core_dump PUBLIC cxx_std_17)

if(NOT MSVC)
  target_compile_options(core_dump PRIVATE -Wall -Wextra -Wpedantic)
endif()

include(GNUInstallDirs)
install(TARGETS core_dump
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
install(DIRECTORY include/
        DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})

include(CTest)
if(BUILD_TESTING)
  add_executable(core_dump_tests tests/test_core_dump.cpp)
  target_link_libraries(core_dump_tests PRIVATE core_dump)
  if(NOT MSVC)
    target_compile_options(core_dump_tests PRIVATE -Wall -Wextra -Wpedantic)
  endif()
  add_test(NAME core_dump_tests COMMAND core_dump_tests)
endif()
