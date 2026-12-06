cmake_minimum_required(VERSION 3.16)
project(ps_2d239e94f0 CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(p9p STATIC
  src/protocol.cpp
  src/server.cpp
)
target_include_directories(p9p PUBLIC include)
target_compile_options(p9p PRIVATE
  -Wall -Wextra -Wconversion -Wpedantic -Werror
)

find_package(Threads REQUIRED)

add_executable(p9p_tests tests/p9p_tests.cpp)
target_link_libraries(p9p_tests PRIVATE p9p Threads::Threads)
target_compile_options(p9p_tests PRIVATE
  -Wall -Wextra -Wconversion -Wpedantic -Werror
)

enable_testing()
add_test(NAME p9p_tests COMMAND p9p_tests)
