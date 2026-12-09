cmake_minimum_required(VERSION 3.16)
project(ps_9802fe1760 CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Embeddable header-only auditing library.
add_library(diraudit INTERFACE)
add_library(diraudit::diraudit ALIAS diraudit)
target_include_directories(diraudit INTERFACE
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)
target_compile_features(diraudit INTERFACE cxx_std_20)

option(DIRAUDIT_BUILD_TESTS "Build diraudit tests" ON)
option(DIRAUDIT_SANITIZERS "Build tests with ASan+UBSan" ON)

if(DIRAUDIT_BUILD_TESTS)
  enable_testing()
  add_executable(diraudit_tests tests/test_diraudit.cpp)
  target_link_libraries(diraudit_tests PRIVATE diraudit::diraudit)
  target_compile_options(diraudit_tests PRIVATE -Wall -Wextra -Wpedantic)
  if(DIRAUDIT_SANITIZERS)
    target_compile_options(diraudit_tests PRIVATE
      -fsanitize=address,undefined -fno-sanitize-recover=all)
    target_link_options(diraudit_tests PRIVATE
      -fsanitize=address,undefined -fno-sanitize-recover=all)
  endif()
  add_test(NAME diraudit_tests COMMAND diraudit_tests)
  # LeakSanitizer requires ptrace, unavailable in some sandboxes.
  set_tests_properties(diraudit_tests PROPERTIES
    ENVIRONMENT "ASAN_OPTIONS=detect_leaks=0")
endif()
