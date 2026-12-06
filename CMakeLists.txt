cmake_minimum_required(VERSION 3.16)
project(flash_decoding LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(Threads REQUIRED)

add_library(flash_decoding STATIC src/flash_decoding.cpp)
add_library(flash_decoding::flash_decoding ALIAS flash_decoding)

target_include_directories(
  flash_decoding
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
)

target_link_libraries(flash_decoding PUBLIC Threads::Threads)
target_compile_features(flash_decoding PUBLIC cxx_std_17)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(
    flash_decoding
    PRIVATE -Wall -Wextra -Wconversion -Werror -pedantic
  )
endif()

include(CTest)
if(BUILD_TESTING)
  add_executable(
    test_flash_decoding
    tests/test_flash_decoding.cpp
  )
  target_link_libraries(
    test_flash_decoding
    PRIVATE flash_decoding::flash_decoding
  )
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(
      test_flash_decoding
      PRIVATE -Wall -Wextra -Wconversion -Werror -pedantic
    )
  endif()
  add_test(NAME flash_decoding COMMAND test_flash_decoding)
endif()
