cmake_minimum_required(VERSION 3.16)
project(erps_v2 CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(ERPS_BUILD_TESTS "Build the ERPS test suite" ON)
option(ERPS_WARNINGS "Enable strict compiler warnings" ON)

add_library(erps_core STATIC
    src/codec.cpp
    src/state_machine.cpp
)

target_include_directories(erps_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

add_library(erps_sim STATIC
    src/ring_sim.cpp
)

target_link_libraries(erps_sim PUBLIC erps_core)

if(ERPS_WARNINGS)
    if(MSVC)
        target_compile_options(erps_core PRIVATE /W4)
        target_compile_options(erps_sim PRIVATE /W4)
    else()
        target_compile_options(erps_core PRIVATE -Wall -Wextra -Wpedantic)
        target_compile_options(erps_sim PRIVATE -Wall -Wextra -Wpedantic)
    endif()
endif()

if(ERPS_BUILD_TESTS)
    enable_testing()

    add_executable(erps_tests
        tests/test_main.cpp
        tests/test_codec.cpp
        tests/test_state_machine.cpp
        tests/test_ring.cpp
    )

    target_link_libraries(erps_tests PRIVATE erps_sim)
    target_include_directories(erps_tests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/tests
    )

    if(ERPS_WARNINGS)
        if(MSVC)
            target_compile_options(erps_tests PRIVATE /W4)
        else()
            target_compile_options(erps_tests PRIVATE -Wall -Wextra -Wpedantic)
        endif()
    endif()

    add_test(NAME erps_tests COMMAND erps_tests)
endif()
