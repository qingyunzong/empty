cmake_minimum_required(VERSION 3.16)
project(ps_a4c720f064 CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(drbdal
    src/crc32c.cpp
    src/types.cpp
    src/bitmap.cpp
    src/storage.cpp
    src/transaction_log.cpp
    src/al_cache.cpp
    src/uuid.cpp
    src/sync_protocol.cpp
)
target_include_directories(drbdal PUBLIC include)
target_compile_options(drbdal PRIVATE
    -Wall -Wextra -Wconversion -Wpedantic -Werror)

enable_testing()
add_subdirectory(tests)
