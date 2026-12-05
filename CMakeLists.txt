cmake_minimum_required(VERSION 3.16)
project(ps_19f29b8fff CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

# The library and every test/example must build cleanly under the required
# strict warning set.
add_compile_options(-Wall -Wextra -Wconversion -Werror)

option(DM_INTEGRITY_BUILD_TESTS "Build dm_integrity test suite" ON)
option(DM_INTEGRITY_BUILD_EXAMPLES "Build dm_integrity examples" ON)
option(DM_INTEGRITY_SANITIZE "Build with AddressSanitizer + UndefinedBehaviorSanitizer" OFF)

if(DM_INTEGRITY_SANITIZE)
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined)
endif()

add_library(dm_integrity STATIC
    src/block_device.cpp
    src/layout.cpp
    src/journal.cpp
    src/sha256.cpp
    src/tags.cpp
    src/integrity_device.cpp
)

set_target_properties(dm_integrity PROPERTIES
    POSITION_INDEPENDENT_CODE ON
)

target_include_directories(dm_integrity PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

if(DM_INTEGRITY_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()

if(DM_INTEGRITY_BUILD_EXAMPLES)
    add_subdirectory(examples)
endif()
