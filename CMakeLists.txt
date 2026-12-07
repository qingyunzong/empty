cmake_minimum_required(VERSION 3.16)
project(ps_8bc0f99813 CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(tomita_glr INTERFACE)
target_include_directories(tomita_glr
    INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_features(tomita_glr INTERFACE cxx_std_17)

enable_testing()
add_executable(glr_tests tests/test_glr.cpp)
target_link_libraries(glr_tests PRIVATE tomita_glr)
target_include_directories(glr_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/tests)
if (MSVC)
    target_compile_options(glr_tests PRIVATE /W4)
else()
    target_compile_options(glr_tests PRIVATE -Wall -Wextra -Wpedantic)
endif()
add_test(NAME glr_tests COMMAND glr_tests)
