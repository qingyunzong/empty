cmake_minimum_required(VERSION 3.16)
project(ps_1be2ba306c CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

# Zero-third-party ASN.1 PER kernel (ITU-T X.691), embeddable as a static lib
# or by compiling src/per_codec.cpp + src/schema_codec.cpp directly.
add_library(per_kernel STATIC
    src/per_codec.cpp
    src/schema_codec.cpp
)
target_include_directories(per_kernel PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(per_kernel PRIVATE -Wall -Wextra -Wpedantic)
endif()

enable_testing()

add_executable(per_tests tests/test_per.cpp)
target_link_libraries(per_tests PRIVATE per_kernel)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(per_tests PRIVATE -Wall -Wextra -Wpedantic)
endif()

add_test(NAME per_tests COMMAND per_tests)

add_executable(per_example examples/basic_usage.cpp)
target_link_libraries(per_example PRIVATE per_kernel)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(per_example PRIVATE -Wall -Wextra -Wpedantic)
endif()
add_test(NAME per_example COMMAND per_example)
