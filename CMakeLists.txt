cmake_minimum_required(VERSION 3.16)
project(ps_4246983ffe CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

add_compile_options(-Wall -Wextra -Wpedantic)

add_library(vdi STATIC src/vdi.cpp)
target_include_directories(vdi PUBLIC include)

enable_testing()
add_executable(vdi_tests tests/test_vdi.cpp)
target_link_libraries(vdi_tests PRIVATE vdi)
add_test(NAME vdi_tests COMMAND vdi_tests)
