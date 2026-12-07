cmake_minimum_required(VERSION 3.16)
project(raid10_kernel CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(raid10
    src/geometry.cpp
    src/volume.cpp
)
target_include_directories(raid10 PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)

include(CTest)
if(BUILD_TESTING)
    add_executable(raid10_tests tests/test_main.cpp)
    target_link_libraries(raid10_tests PRIVATE raid10)
    add_test(NAME raid10_tests COMMAND raid10_tests)
endif()
