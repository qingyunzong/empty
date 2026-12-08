cmake_minimum_required(VERSION 3.16)
project(ps_f86b5faeaa CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

option(LSFS_ENABLE_SANITIZERS "Build with AddressSanitizer and UndefinedBehaviorSanitizer" OFF)

add_library(lsfs STATIC
    src/crc32c.cpp
    src/block_device.cpp
    src/metadata.cpp
    src/dir_codec.cpp
    src/filesystem.cpp
)
target_include_directories(lsfs PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)
target_compile_options(lsfs PRIVATE -Wall -Wextra -Wpedantic -Wno-unused-parameter)

if(LSFS_ENABLE_SANITIZERS)
    target_compile_options(lsfs PUBLIC -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(lsfs PUBLIC -fsanitize=address,undefined)
endif()

enable_testing()
add_subdirectory(tests)

add_executable(lsfs_demo demo/demo.cpp)
target_link_libraries(lsfs_demo PRIVATE lsfs)
target_compile_options(lsfs_demo PRIVATE -Wall -Wextra -Wpedantic)
add_test(NAME demo_smoke COMMAND lsfs_demo)
