cmake_minimum_required(VERSION 3.16)
project(ps_c4a30ec1bd CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(nsh
    src/nsh_packet.cpp
    src/forwarding.cpp
)
target_include_directories(nsh PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)

target_compile_options(nsh PRIVATE
    -Wall -Wextra -Wconversion -Wsign-conversion -Wpedantic -Werror
)

enable_testing()

add_executable(nsh_tests
    tests/test_main.cpp
    tests/test_codec.cpp
    tests/test_forwarding.cpp
)
target_link_libraries(nsh_tests PRIVATE nsh)
target_include_directories(nsh_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
target_compile_options(nsh_tests PRIVATE
    -Wall -Wextra -Wconversion -Wsign-conversion -Wpedantic -Werror
)

add_test(NAME nsh_tests COMMAND nsh_tests)
