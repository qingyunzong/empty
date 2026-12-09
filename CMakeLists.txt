cmake_minimum_required(VERSION 3.20)
project(ringlog_epoch_guard CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

option(RINGLOG_BUILD_TESTS "Build ringlog tests and fault simulator" ON)
option(RINGLOG_ENABLE_TSAN "Build tests with ThreadSanitizer" OFF)

add_library(ringlog_core STATIC
    src/format.cpp
    src/posix_storage.cpp
    src/memory_storage.cpp
    src/ringlog.cpp
)

target_include_directories(ringlog_core PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)

target_compile_options(ringlog_core PRIVATE
    -Wall -Wextra -Wpedantic -Wshadow -Wconversion
)

find_package(Threads REQUIRED)
target_link_libraries(ringlog_core PUBLIC Threads::Threads)

if(RINGLOG_ENABLE_TSAN)
    target_compile_options(ringlog_core PRIVATE -fsanitize=thread -g -O1)
    target_link_options(ringlog_core PUBLIC -fsanitize=thread -g -O1)
endif()

if(RINGLOG_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
