cmake_minimum_required(VERSION 3.16)
project(chunkio LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(CHUNKIO_ENABLE_SANITIZERS "Build tests with ASan + UBSan" ON)

add_library(chunkio INTERFACE)
target_include_directories(chunkio INTERFACE
    ${CMAKE_CURRENT_SOURCE_DIR}/include)

enable_testing()
add_subdirectory(tests)
