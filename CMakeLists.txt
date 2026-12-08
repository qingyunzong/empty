cmake_minimum_required(VERSION 3.16)
project(ps_abe81cbd7e CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(autopath
    src/dns.cpp
    src/ip.cpp
    src/registry.cpp
    src/zone.cpp
    src/engine.cpp
)
target_include_directories(autopath PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)

if(MSVC)
    target_compile_options(autopath PRIVATE /W4)
else()
    target_compile_options(autopath PRIVATE -Wall -Wextra -Wpedantic)
endif()

include(CTest)
if(BUILD_TESTING)
    add_executable(autopath_tests tests/test_main.cpp)
    target_link_libraries(autopath_tests PRIVATE autopath)
    add_test(NAME autopath_tests COMMAND autopath_tests)
endif()
