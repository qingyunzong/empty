cmake_minimum_required(VERSION 3.16)
project(zstd_lite LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

add_library(zstd_lite
  src/xxhash64.cpp
  src/bitstream.cpp
  src/fse.cpp
  src/sequence.cpp
  src/encoder.cpp
  src/decoder.cpp
)

target_include_directories(zstd_lite PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(zstd_lite PRIVATE
    -Wall -Wextra -Wconversion -Werror
  )
endif()

option(ZSTD_LITE_BUILD_TESTS "Build the zstd_lite tests" ON)

if(ZSTD_LITE_BUILD_TESTS)
  enable_testing()
  add_executable(zstd_lite_tests tests/tests.cpp)
  target_link_libraries(zstd_lite_tests PRIVATE zstd_lite)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(zstd_lite_tests PRIVATE
      -Wall -Wextra -Wconversion -Werror
    )
  endif()
  add_test(NAME zstd_lite_tests COMMAND zstd_lite_tests)
endif()
