cmake_minimum_required(VERSION 3.20)
project(boxstream LANGUAGES CXX VERSION 1.0.0)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

option(BOXSTREAM_BUILD_TESTS "Build unit, regression and benchmark targets" ON)
option(BOXSTREAM_BUILD_TOOLS "Build boxdump CLI" ON)
option(BOXSTREAM_ASAN "Build with AddressSanitizer + UndefinedBehaviorSanitizer" OFF)
option(BOXSTREAM_WERROR "Treat compiler warnings as errors" ON)

enable_testing()

if(BOXSTREAM_ASAN)
  message(STATUS "boxstream: enabling ASan + UBSan")
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all)
  add_link_options(-fsanitize=address,undefined)
endif()

add_library(boxstream STATIC
  src/box_parser.cpp
)
add_library(boxstream::boxstream ALIAS boxstream)

target_include_directories(boxstream
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
)
target_compile_features(boxstream PUBLIC cxx_std_20)

set(BOXSTREAM_WARNING_FLAGS
  -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wsign-conversion
)
target_compile_options(boxstream PRIVATE ${BOXSTREAM_WARNING_FLAGS})
if(BOXSTREAM_WERROR)
  target_compile_options(boxstream PRIVATE -Werror)
endif()

include(GNUInstallDirs)
install(TARGETS boxstream
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
)
install(DIRECTORY include/boxstream
  DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
)

if(BOXSTREAM_BUILD_TESTS)
  add_executable(boxstream_unit_tests tests/unit_tests.cpp)
  target_link_libraries(boxstream_unit_tests PRIVATE boxstream)
  target_compile_options(boxstream_unit_tests PRIVATE ${BOXSTREAM_WARNING_FLAGS})
  if(BOXSTREAM_WERROR)
    target_compile_options(boxstream_unit_tests PRIVATE -Werror)
  endif()
  add_test(NAME boxstream_unit_tests COMMAND boxstream_unit_tests)

  add_executable(boxstream_random_regression tests/random_regression.cpp)
  target_link_libraries(boxstream_random_regression PRIVATE boxstream)
  target_compile_options(boxstream_random_regression PRIVATE ${BOXSTREAM_WARNING_FLAGS})
  if(BOXSTREAM_WERROR)
    target_compile_options(boxstream_random_regression PRIVATE -Werror)
  endif()
  add_test(NAME boxstream_random_malformed_regression
    COMMAND boxstream_random_regression --iterations 20000 --seed 20261209)
  set_tests_properties(boxstream_random_malformed_regression PROPERTIES
    TIMEOUT 300
    )

  add_executable(boxstream_bench_reject tests/bench_reject.cpp)
  target_link_libraries(boxstream_bench_reject PRIVATE boxstream)
  target_compile_options(boxstream_bench_reject PRIVATE ${BOXSTREAM_WARNING_FLAGS})
  if(BOXSTREAM_WERROR)
    target_compile_options(boxstream_bench_reject PRIVATE -Werror)
  endif()
  add_test(NAME boxstream_reject_microbench COMMAND boxstream_bench_reject)
  set_tests_properties(boxstream_reject_microbench PROPERTIES TIMEOUT 60)
endif()

if(BOXSTREAM_BUILD_TOOLS)
  add_executable(boxdump tools/boxdump.cpp)
  target_link_libraries(boxdump PRIVATE boxstream)
  target_compile_options(boxdump PRIVATE ${BOXSTREAM_WARNING_FLAGS})
  if(BOXSTREAM_WERROR)
    target_compile_options(boxdump PRIVATE -Werror)
  endif()
  add_test(NAME boxdump_fixture_smoke
    COMMAND boxdump ${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/sample_nested.bin)
endif()

add_executable(boxstream_example examples/embed_example.cpp)
target_link_libraries(boxstream_example PRIVATE boxstream)
target_compile_options(boxstream_example PRIVATE ${BOXSTREAM_WARNING_FLAGS})
if(BOXSTREAM_WERROR)
  target_compile_options(boxstream_example PRIVATE -Werror)
endif()
add_test(NAME boxstream_embed_example COMMAND boxstream_example)

if(BOXSTREAM_ASAN)
  # 某些沙箱/ptrace 环境下 LeakSanitizer 无法初始化（与本库逻辑无关）；
  # 内存越界、UAF、未定义行为等核心检查仍由 ASan/UBSan 执行。
  set(_boxstream_sanitizer_env
    "ASAN_OPTIONS=detect_leaks=0:abort_on_error=1:halt_on_error=1:symbolize=1"
    "UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1")
  set_tests_properties(
    boxstream_unit_tests
    boxstream_random_malformed_regression
    boxstream_reject_microbench
    boxdump_fixture_smoke
    boxstream_embed_example
    PROPERTIES ENVIRONMENT "${_boxstream_sanitizer_env}")
endif()
