cmake_minimum_required(VERSION 3.16)
project(ps_4b7022e94f LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(Threads REQUIRED)

add_library(mga STATIC
    src/tip.cpp
    src/delta.cpp
    src/version_chain.cpp
    src/engine.cpp
)

add_library(mga::mga ALIAS mga)

target_include_directories(mga PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)

target_compile_features(mga PUBLIC cxx_std_17)

target_compile_options(mga PRIVATE
    -Wall
    -Wextra
    -Wconversion
    -Werror
)

target_link_libraries(mga PUBLIC Threads::Threads)

enable_testing()

add_executable(mga_tests tests/mga_tests.cpp)
target_link_libraries(mga_tests PRIVATE mga)
target_compile_options(mga_tests PRIVATE
    -Wall
    -Wextra
    -Wconversion
    -Werror
)

add_test(NAME mga_tests COMMAND mga_tests)
