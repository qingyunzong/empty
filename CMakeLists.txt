cmake_minimum_required(VERSION 3.16)
project(ps_63853229c8 CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(Threads REQUIRED)

add_library(smq STATIC
  src/policy.cpp
  src/engine.cpp
  src/metadata.cpp
)
target_include_directories(smq PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_compile_options(smq PRIVATE
  -Wall
  -Wextra
  -Wconversion
  -Werror
)
target_link_libraries(smq PUBLIC Threads::Threads)

add_executable(smq_tests tests/test_smq.cpp tests/trace_util.cpp)
target_link_libraries(smq_tests PRIVATE smq)
target_compile_options(smq_tests PRIVATE
  -Wall
  -Wextra
  -Wconversion
  -Werror
)

add_executable(smq_bench tests/benchmark.cpp tests/trace_util.cpp)
target_link_libraries(smq_bench PRIVATE smq)
target_compile_options(smq_bench PRIVATE
  -Wall
  -Wextra
  -Wconversion
  -Werror
)

enable_testing()
add_test(NAME smq_tests COMMAND smq_tests)
add_test(NAME smq_bench COMMAND smq_bench)
