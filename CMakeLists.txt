cmake_minimum_required(VERSION 3.16)
project(segdir CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

add_compile_options(-Wall -Wextra -Wpedantic)

add_library(segdir STATIC
  src/directory.cpp
  src/manifest.cpp
  src/wal.cpp
  src/util.cpp
)
target_include_directories(segdir PUBLIC include)
target_include_directories(segdir PRIVATE src)

find_package(Threads REQUIRED)
target_link_libraries(segdir PUBLIC Threads::Threads)

enable_testing()
add_subdirectory(tests)
add_subdirectory(bench)
