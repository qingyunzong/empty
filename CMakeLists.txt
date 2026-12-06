cmake_minimum_required(VERSION 3.16)
project(gsb_exchange_buffer CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(gsb_exchange_buffer STATIC
  src/exchange_buffer.cpp
)
add_library(gsb::exchange_buffer ALIAS gsb_exchange_buffer)
target_compile_features(gsb_exchange_buffer PUBLIC cxx_std_17)
target_include_directories(gsb_exchange_buffer PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/include"
)
target_compile_options(gsb_exchange_buffer PRIVATE
  -Wall
  -Wextra
  -Wconversion
  -Werror
)

option(GSB_BUILD_TESTS "Build exchange buffer tests" ON)
if(GSB_BUILD_TESTS)
  enable_testing()
  add_executable(exchange_buffer_tests
    tests/exchange_buffer_tests.cpp
  )
  target_link_libraries(exchange_buffer_tests PRIVATE gsb_exchange_buffer)
  target_compile_options(exchange_buffer_tests PRIVATE
    -Wall
    -Wextra
    -Wconversion
    -Werror
  )
  add_test(NAME exchange_buffer_tests COMMAND exchange_buffer_tests)
endif()
