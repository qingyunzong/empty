cmake_minimum_required(VERSION 3.16)
project(skmap_engine VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Debug CACHE STRING "Build type" FORCE)
endif()

option(SKMAP_BUILD_TESTS "Build the skmap C++17 test suite" ON)

add_library(skmap STATIC
    src/types.cpp
    src/scatterlist.cpp
    src/sock_map.cpp
    src/socket.cpp
    src/policy.cpp
    src/engine.cpp
)

add_library(skmap::skmap ALIAS skmap)

target_include_directories(skmap PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)

target_compile_features(skmap PUBLIC cxx_std_17)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(skmap PRIVATE
        -Wall
        -Wextra
        -Wconversion
        -Werror
    )
endif()

include(GNUInstallDirs)
install(TARGETS skmap
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)
install(DIRECTORY include/skmap
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
    FILES_MATCHING PATTERN "*.hpp"
)

if(SKMAP_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
