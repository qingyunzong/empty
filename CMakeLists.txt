cmake_minimum_required(VERSION 3.16)
project(ps_8b05a2a3a0 CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

option(SU_BUILD_TESTS "Build the Seccomp unotify state-machine and kernel tests" ON)

add_library(seccomp_unotify STATIC
    src/types.cpp
    src/status.cpp
    src/coordinator.cpp
    src/linux_backend.cpp
    src/filter.cpp
    src/supervisor.cpp
)
add_library(seccomp_unotify::seccomp_unotify ALIAS seccomp_unotify)

target_include_directories(seccomp_unotify PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)
target_compile_features(seccomp_unotify PUBLIC cxx_std_17)

# The task mandates the strict warning gate for the whole library.
target_compile_options(seccomp_unotify PRIVATE
    -Wall
    -Wextra
    -Wconversion
    -Werror
)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_compile_definitions(seccomp_unotify PUBLIC _GNU_SOURCE)
endif()

find_package(Threads REQUIRED)
target_link_libraries(seccomp_unotify PUBLIC Threads::Threads)

add_custom_target(check
    COMMAND ${CMAKE_CTEST_COMMAND} --output-on-failure
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
    COMMENT "Running Seccomp unotify test suite"
)

if(SU_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()

option(SU_BUILD_EXAMPLES "Build the embedding example" ON)
if(SU_BUILD_EXAMPLES)
    add_executable(su_example_supervisor examples/supervisor_demo.cpp)
    target_link_libraries(su_example_supervisor PRIVATE seccomp_unotify)
    target_compile_options(su_example_supervisor PRIVATE
        -Wall
        -Wextra
        -Wconversion
        -Werror
    )
endif()
