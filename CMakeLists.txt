cmake_minimum_required(VERSION 3.16)
project(ps_ffe4f54296 CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

add_compile_options(-Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wsign-conversion)

add_library(sixlowpan
    src/types.cpp
    src/nhc.cpp
    src/iphc.cpp
    src/fragment.cpp
)
target_include_directories(sixlowpan PUBLIC include)

enable_testing()

add_executable(test_iphc tests/test_iphc.cpp tests/test_framework.cpp)
target_link_libraries(test_iphc PRIVATE sixlowpan)
add_test(NAME iphc COMMAND test_iphc)

add_executable(test_nhc tests/test_nhc.cpp tests/test_framework.cpp)
target_link_libraries(test_nhc PRIVATE sixlowpan)
add_test(NAME nhc COMMAND test_nhc)

add_executable(test_fragment tests/test_fragment.cpp tests/test_framework.cpp)
target_link_libraries(test_fragment PRIVATE sixlowpan)
add_test(NAME fragment COMMAND test_fragment)

add_executable(test_integration tests/test_integration.cpp tests/test_framework.cpp)
target_link_libraries(test_integration PRIVATE sixlowpan)
add_test(NAME integration COMMAND test_integration)
