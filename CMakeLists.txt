cmake_minimum_required(VERSION 3.16)
project(ps_24344fc750 CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(erspan_core STATIC src/erspan.cpp)
target_include_directories(erspan_core PUBLIC include)
target_compile_options(erspan_core PRIVATE
    -Wall -Wextra -Wconversion -Werror
)

add_executable(erspan_tests tests/erspan_tests.cpp)
target_link_libraries(erspan_tests PRIVATE erspan_core)
target_compile_options(erspan_tests PRIVATE
    -Wall -Wextra -Wconversion -Werror
)

enable_testing()
add_test(NAME erspan_tests COMMAND erspan_tests)
