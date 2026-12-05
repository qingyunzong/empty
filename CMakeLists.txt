cmake_minimum_required(VERSION 3.16)
project(ps_a78f40d77d CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

# Embeddable FFS cylinder-group / fragment-upgrade / cluster core.
add_library(ffs_core STATIC
    src/ffs.cpp
)
target_include_directories(ffs_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_compile_options(ffs_core PRIVATE
    -Wall -Wextra -Wconversion -Werror
)

enable_testing()

add_executable(test_ffs
    tests/test_ffs.cpp
)
target_link_libraries(test_ffs PRIVATE ffs_core)
target_compile_options(test_ffs PRIVATE
    -Wall -Wextra -Wconversion -Werror
)

add_test(NAME ffs_core_tests COMMAND test_ffs)
