cmake_minimum_required(VERSION 3.16)
project(ps_cd13472f22 CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(adcore INTERFACE)
target_include_directories(adcore INTERFACE
    "${CMAKE_CURRENT_SOURCE_DIR}/include")
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(adcore INTERFACE -Wall -Wextra -Wpedantic -Wno-unused-parameter)
endif()

enable_testing()

function(add_adcore_test name source)
    add_executable(${name} ${source})
    target_link_libraries(${name} PRIVATE adcore)
    add_test(NAME ${name} COMMAND ${name})
endfunction()

add_adcore_test(test_tape tests/test_tape.cpp)
add_adcore_test(test_prune tests/test_prune.cpp)
add_adcore_test(test_hvp tests/test_hvp.cpp)
add_adcore_test(test_revolve tests/test_revolve.cpp)

add_executable(adcore_demo examples/demo.cpp)
target_link_libraries(adcore_demo PRIVATE adcore)
