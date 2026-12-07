cmake_minimum_required(VERSION 3.16)
project(ps_974d726ab5 CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

add_library(alerteng STATIC
  src/labels.cpp
  src/matchers.cpp
  src/nfa.cpp
  src/engine.cpp
  src/routing.cpp
)
target_include_directories(alerteng PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_options(alerteng PRIVATE -Wall -Wextra -Wpedantic)

enable_testing()
add_subdirectory(tests)
