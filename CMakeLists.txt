cmake_minimum_required(VERSION 3.16)
project(ps_e7b4552d87 CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(lora_sgmv STATIC
    src/lora_sgmv.cpp
)
target_include_directories(lora_sgmv PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_compile_options(lora_sgmv PRIVATE
    -Wall -Wextra -Wconversion -Wsign-conversion -Wpedantic -Werror
)

enable_testing()
add_executable(lora_sgmv_tests
    tests/test_main.cpp
    tests/test_sgmv.cpp
    tests/test_pool.cpp
    tests/test_scheduler.cpp
    tests/test_integration.cpp
)
target_include_directories(lora_sgmv_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/tests
)
target_link_libraries(lora_sgmv_tests PRIVATE lora_sgmv)
target_compile_options(lora_sgmv_tests PRIVATE
    -Wall -Wextra -Wconversion -Wsign-conversion -Wpedantic -Werror
)
add_test(NAME lora_sgmv_tests COMMAND lora_sgmv_tests)
