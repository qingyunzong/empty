cmake_minimum_required(VERSION 3.16)
project(ps_aa3cb2ac0f CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(io_scheduler
    src/hierarchical_io_scheduler.cpp
)
target_include_directories(io_scheduler PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_compile_options(io_scheduler PRIVATE
    $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall -Wextra -Wpedantic>
)

include(CTest)
if(BUILD_TESTING)
    add_executable(io_scheduler_tests
        tests/test_hierarchical_io_scheduler.cpp
    )
    target_link_libraries(io_scheduler_tests PRIVATE io_scheduler)
    target_compile_options(io_scheduler_tests PRIVATE
        $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall -Wextra -Wpedantic>
    )
    add_test(NAME io_scheduler_tests COMMAND io_scheduler_tests)
endif()
