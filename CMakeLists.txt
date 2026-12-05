cmake_minimum_required(VERSION 3.16)
project(ps_d01e465632 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Debug CACHE STRING "Build type" FORCE)
endif()

set(GPT_STRICT_WARNINGS
    -Wall
    -Wextra
    -Wconversion
    -Werror
)

add_library(gptcore STATIC
    src/gpt.cpp
)
add_library(gpt::core ALIAS gptcore)
target_include_directories(gptcore PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)
target_compile_options(gptcore PRIVATE ${GPT_STRICT_WARNINGS})

enable_testing()

add_executable(gpt_tests
    tests/test_gpt.cpp
)
target_link_libraries(gpt_tests PRIVATE gptcore)
target_compile_options(gpt_tests PRIVATE ${GPT_STRICT_WARNINGS})
add_test(NAME gpt_tests COMMAND gpt_tests)

add_executable(gpttool
    tools/gpt_tool.cpp
)
target_link_libraries(gpttool PRIVATE gptcore)
target_compile_options(gpttool PRIVATE ${GPT_STRICT_WARNINGS})

find_program(BASH_EXECUTABLE bash)
if(BASH_EXECUTABLE)
    add_test(NAME gpttool_smoke
        COMMAND ${BASH_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/cli_smoke.sh
                $<TARGET_FILE:gpttool>
                ${CMAKE_BINARY_DIR}/cli-smoke)
endif()
