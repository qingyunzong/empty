cmake_minimum_required(VERSION 3.16)
project(mini_blobdb CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(mini_blobdb
    src/crc32.cpp
    src/coding.cpp
    src/blob_index.cpp
    src/compression.cpp
    src/blob_file.cpp
    src/blob_db.cpp
    src/kv_engine.cpp
    src/snapshot.cpp
)
target_include_directories(mini_blobdb PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_options(mini_blobdb PRIVATE -Wall -Wextra -Wconversion -Werror)

enable_testing()
add_subdirectory(tests)
