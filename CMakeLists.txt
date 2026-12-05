cmake_minimum_required(VERSION 3.16)
project(ps_f9df0e42de CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Debug CACHE STRING "Build type" FORCE)
endif()

add_library(rdma_core STATIC
    src/rdma_core.cpp
)
target_include_directories(rdma_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_compile_options(rdma_core PRIVATE
    -Wall
    -Wextra
    -Wconversion
    -Werror
)

add_executable(rdma_core_tests
    tests/test_rdma_core.cpp
)
target_link_libraries(rdma_core_tests PRIVATE rdma_core)
target_compile_options(rdma_core_tests PRIVATE
    -Wall
    -Wextra
    -Wconversion
    -Werror
)

enable_testing()
add_test(NAME rdma_core_tests COMMAND rdma_core_tests)
