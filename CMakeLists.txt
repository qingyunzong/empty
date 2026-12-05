cmake_minimum_required(VERSION 3.16)
project(ps_502cdfcd05 CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(GSB_BUILD_TESTS "Build generational slab cache tests" ON)

find_package(Threads REQUIRED)

add_library(gsb_slab_cache STATIC
    src/generational_slab_cache.cpp
    include/gsb/generational_slab_cache.hpp
)

target_include_directories(gsb_slab_cache PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_link_libraries(gsb_slab_cache PUBLIC Threads::Threads)

target_compile_options(gsb_slab_cache PRIVATE
    -Wall
    -Wextra
    -Wconversion
    -Werror
)

if(GSB_BUILD_TESTS)
    enable_testing()

    add_executable(test_generational_cache
        tests/test_generational_cache.cpp
    )

    target_link_libraries(test_generational_cache PRIVATE gsb_slab_cache)

    target_compile_options(test_generational_cache PRIVATE
        -Wall
        -Wextra
        -Wconversion
        -Werror
    )

    add_test(
        NAME generational_slab_cache
        COMMAND test_generational_cache
    )
endif()
