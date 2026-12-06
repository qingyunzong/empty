cmake_minimum_required(VERSION 3.16)
project(ps_7633124713 CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(wbwi STATIC
  src/write_batch_with_index.cpp
)
target_include_directories(wbwi PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_compile_options(wbwi PRIVATE
  -Wall -Wextra -Wconversion -Werror
)

enable_testing()
add_executable(wbwi_tests
  tests/test_main.cpp
  tests/test_savepoint.cpp
  tests/test_merge.cpp
  tests/test_iterator.cpp
  tests/test_fuzz.cpp
)
target_include_directories(wbwi_tests PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/tests
)
target_link_libraries(wbwi_tests PRIVATE wbwi)
target_compile_options(wbwi_tests PRIVATE
  -Wall -Wextra -Wconversion -Werror
)
add_test(NAME wbwi_tests COMMAND wbwi_tests)
