cmake_minimum_required(VERSION 3.16)
project(ps_3a18ab3e94 CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

# Embeddable, zero-third-party-dependency IEEE 802.1CB-2017 FRER module:
# R-TAG codec + sequence generation, vector/match recovery, latent error
# detection. Built as a static library so the forwarding plane can link it
# directly into a switch firmware / daemon.
add_library(frer STATIC
    src/rtag.cpp
    src/recovery.cpp
    src/latent_error.cpp
)
add_library(frer::frer ALIAS frer)

target_include_directories(frer PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)
target_compile_features(frer PUBLIC cxx_std_17)

if(MSVC)
    target_compile_options(frer PRIVATE /W4)
else()
    target_compile_options(frer PRIVATE -Wall -Wextra -Wpedantic -Wshadow)
endif()

option(FRER_BUILD_TESTS "Build deterministic FRER event tests" ON)
if(FRER_BUILD_TESTS)
    enable_testing()
    add_executable(frer_tests tests/test_frer.cpp)
    target_link_libraries(frer_tests PRIVATE frer)
    if(MSVC)
        target_compile_options(frer_tests PRIVATE /W4)
    else()
        target_compile_options(frer_tests PRIVATE -Wall -Wextra -Wpedantic -Wshadow)
    endif()
    add_test(NAME frer_tests COMMAND frer_tests)

    add_executable(frer_demo examples/frer_demo.cpp)
    target_link_libraries(frer_demo PRIVATE frer)
    if(MSVC)
        target_compile_options(frer_demo PRIVATE /W4)
    else()
        target_compile_options(frer_demo PRIVATE -Wall -Wextra -Wpedantic -Wshadow)
    endif()
    add_test(NAME frer_demo COMMAND frer_demo)
endif()
