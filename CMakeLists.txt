cmake_minimum_required(VERSION 3.16)
project(flash_attention2_core CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(flash_attention_core STATIC
    src/flash_attention.cpp)
target_include_directories(flash_attention_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_features(flash_attention_core PUBLIC cxx_std_17)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(flash_attention_core PRIVATE
        -Wall
        -Wextra
        -Wconversion
        -Werror)
endif()

enable_testing()

add_executable(flash_attention_tests
    tests/test_flash_attention.cpp)
target_link_libraries(flash_attention_tests PRIVATE flash_attention_core)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(flash_attention_tests PRIVATE
        -Wall
        -Wextra
        -Wconversion
        -Werror)
endif()

add_test(NAME flash_attention_tests COMMAND flash_attention_tests)
