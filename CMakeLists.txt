cmake_minimum_required(VERSION 3.20)
project(hot_handle_kernel CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type" FORCE)
endif()

option(HOT_HANDLE_BUILD_TESTS "Build unit and stress tests" ON)
option(HOT_HANDLE_BUILD_EXAMPLE "Build index hot-swap example" ON)
option(HOT_HANDLE_SANITIZE_THREAD "Build tests with ThreadSanitizer" OFF)
option(HOT_HANDLE_SANITIZE_ADDRESS "Build tests with AddressSanitizer and UBSan" OFF)

add_library(hot_handle INTERFACE)
target_include_directories(hot_handle INTERFACE
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)
find_package(Threads REQUIRED)
target_link_libraries(hot_handle INTERFACE Threads::Threads)

if(HOT_HANDLE_SANITIZE_THREAD AND HOT_HANDLE_SANITIZE_ADDRESS)
  message(FATAL_ERROR "HOT_HANDLE_SANITIZE_THREAD and HOT_HANDLE_SANITIZE_ADDRESS are mutually exclusive")
endif()

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(hot_handle INTERFACE -Wall -Wextra -Wpedantic -Wconversion -Wshadow)
endif()

enable_testing()

if(HOT_HANDLE_BUILD_TESTS)
  add_executable(hot_handle_core_test tests/test_core.cpp)
  target_link_libraries(hot_handle_core_test PRIVATE hot_handle)

  add_executable(hot_handle_stress_test tests/stress_switch.cpp)
  target_link_libraries(hot_handle_stress_test PRIVATE hot_handle)

  if(HOT_HANDLE_SANITIZE_THREAD)
    foreach(target hot_handle_core_test hot_handle_stress_test)
      target_compile_options(${target} PRIVATE -g -O1 -fsanitize=thread -fno-omit-frame-pointer)
      target_link_options(${target} PRIVATE -fsanitize=thread)
    endforeach()
  elseif(HOT_HANDLE_SANITIZE_ADDRESS)
    foreach(target hot_handle_core_test hot_handle_stress_test)
      target_compile_options(${target} PRIVATE -g -O1 -fsanitize=address,undefined -fno-omit-frame-pointer)
      target_link_options(${target} PRIVATE -fsanitize=address,undefined)
    endforeach()
  endif()

  add_test(NAME hot_handle_core COMMAND hot_handle_core_test)
  add_test(NAME hot_handle_stress_quick
    COMMAND hot_handle_stress_test --quick
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
  )
endif()

if(HOT_HANDLE_BUILD_EXAMPLE)
  add_executable(hot_handle_index_example examples/index_hot_swap.cpp)
  target_link_libraries(hot_handle_index_example PRIVATE hot_handle)
endif()
