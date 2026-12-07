cmake_minimum_required(VERSION 3.16)
project(ps_b728df5093 CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

add_library(lisp STATIC
    src/ip_address.cpp
    src/rloc_selector.cpp
    src/version.cpp
    src/lisp_header.cpp
    src/map_cache.cpp
    src/forwarder.cpp
)

target_include_directories(lisp PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
)

target_compile_features(lisp PUBLIC cxx_std_17)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(lisp PRIVATE -Wall -Wextra -Wpedantic)
endif()

enable_testing()

add_executable(lisp_tests
    tests/main.cpp
    tests/test_map_cache.cpp
    tests/test_rloc_selector.cpp
    tests/test_lisp_header.cpp
    tests/test_map_version.cpp
    tests/test_integration.cpp
)
target_link_libraries(lisp_tests PRIVATE lisp)
target_include_directories(lisp_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(lisp_tests PRIVATE -Wall -Wextra -Wpedantic)
endif()

add_test(NAME lisp_unit_tests COMMAND lisp_tests)

add_executable(lisp_example examples/basic_usage.cpp)
target_link_libraries(lisp_example PRIVATE lisp)
target_compile_features(lisp_example PRIVATE cxx_std_17)
