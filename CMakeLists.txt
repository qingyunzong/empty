cmake_minimum_required(VERSION 3.16)
project(objverify LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(OBJVERIFY_ENABLE_SANITIZERS
       "Build the library and tests with ASan/UBSan instrumentation" ON)

add_library(objverify
  src/object_verifier.cpp
  src/verify_xcoff64.cpp
  src/verify_ecoff.cpp
)
target_include_directories(objverify
  PUBLIC  ${CMAKE_CURRENT_SOURCE_DIR}/include
  PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_compile_options(objverify PRIVATE
  -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wsign-conversion
)

find_package(Threads REQUIRED)

enable_testing()
add_executable(objverify_tests
  tests/test_main.cpp
  tests/test_builder.hpp
  tests/test_xcoff64.cpp
  tests/test_ecoff.cpp
  tests/test_adversarial.cpp
)
target_link_libraries(objverify_tests PRIVATE objverify Threads::Threads)
target_include_directories(objverify_tests PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
)
add_test(NAME objverify_tests COMMAND objverify_tests)

if(OBJVERIFY_ENABLE_SANITIZERS)
  set(objverify_sanitizers
    -fsanitize=address,undefined
    -fno-omit-frame-pointer
    -fno-sanitize-recover=all
  )
  target_compile_options(objverify PRIVATE ${objverify_sanitizers})
  target_compile_options(objverify_tests PRIVATE ${objverify_sanitizers})
  target_link_options(objverify_tests PRIVATE
    -fsanitize=address,undefined -fno-sanitize-recover=all
  )
  # LSan cannot inspect worker threads reliably in constrained sandboxes;
  # ASan/UBSan coverage is retained in full.
  set_tests_properties(objverify_tests PROPERTIES
    ENVIRONMENT "ASAN_OPTIONS=detect_leaks=0:abort_on_error=1;UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1"
  )
endif()
