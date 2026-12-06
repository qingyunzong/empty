cmake_minimum_required(VERSION 3.16)
project(perfcollect LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(perfcollect INTERFACE)
target_include_directories(perfcollect
    INTERFACE
        ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_features(perfcollect INTERFACE cxx_std_17)

include(CTest)

if(BUILD_TESTING)
    find_package(Threads REQUIRED)
    add_executable(perfcollect_tests tests/perf_collector_test.cpp)
    target_link_libraries(perfcollect_tests PRIVATE perfcollect Threads::Threads)

    if(MSVC)
        target_compile_options(perfcollect_tests PRIVATE /W4 /WX)
    else()
        target_compile_options(perfcollect_tests PRIVATE
            -Wall
            -Wextra
            -Wconversion
            -Werror)
    endif()

    add_test(NAME perfcollect_tests COMMAND perfcollect_tests)
endif()
