cmake_minimum_required(VERSION 3.16)
project(ps_d41f1faa2e CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(braun_ssa src/braun_ssa.cpp)
target_include_directories(braun_ssa PUBLIC include)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(braun_ssa PRIVATE -Wall -Wextra)
endif()

enable_testing()

add_executable(braun_ssa_tests tests/test_braun_ssa.cpp)
target_link_libraries(braun_ssa_tests PRIVATE braun_ssa)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(braun_ssa_tests PRIVATE -Wall -Wextra)
endif()

add_test(NAME braun_ssa_tests COMMAND braun_ssa_tests)
