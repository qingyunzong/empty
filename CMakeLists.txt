cmake_minimum_required(VERSION 3.16)
project(ps_441843ff47 CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(fp8_engine STATIC
    src/fp8_codec.cpp
    src/delayed_scaling.cpp
)
target_include_directories(fp8_engine PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_compile_features(fp8_engine PUBLIC cxx_std_17)
target_compile_options(fp8_engine PRIVATE
    -Wall
    -Wextra
    -Wconversion
    -Werror
)

enable_testing()

add_executable(test_fp8_engine tests/test_fp8.cpp)
target_link_libraries(test_fp8_engine PRIVATE fp8_engine)
target_compile_features(test_fp8_engine PRIVATE cxx_std_17)
target_compile_options(test_fp8_engine PRIVATE
    -Wall
    -Wextra
    -Wconversion
    -Werror
)

add_test(NAME fp8_engine_tests COMMAND test_fp8_engine)

add_executable(fp8_basic_example examples/basic_usage.cpp)
target_link_libraries(fp8_basic_example PRIVATE fp8_engine)
target_compile_features(fp8_basic_example PRIVATE cxx_std_17)
target_compile_options(fp8_basic_example PRIVATE
    -Wall
    -Wextra
    -Wconversion
    -Werror
)
