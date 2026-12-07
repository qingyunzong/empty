cmake_minimum_required(VERSION 3.16)
project(gsb_controlplane_reflector LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

find_package(Threads REQUIRED)

# Zero third-party dependency core engine: static library + public headers.
add_library(gsb_cp STATIC
    src/version.cpp
    src/object.cpp
    src/store.cpp
    src/delta_fifo.cpp
    src/reflector.cpp
    src/resync_loop.cpp
)

add_library(gsb::cp ALIAS gsb_cp)

target_include_directories(gsb_cp PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_link_libraries(gsb_cp PUBLIC Threads::Threads)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gsb_cp PRIVATE
        -Wall -Wextra -Wpedantic -Wshadow -Wold-style-cast
    )
    add_executable(gsb_tests
        tests/main.cpp
        tests/test_version_guard.cpp
        tests/test_gone_tombstone.cpp
        tests/test_delta_fifo.cpp
        tests/test_resync.cpp
    )
    target_link_libraries(gsb_tests PRIVATE gsb_cp)
    target_compile_options(gsb_tests PRIVATE
        -Wall -Wextra -Wpedantic -Wshadow -Wold-style-cast
    )

    add_executable(gsb_quickstart examples/quickstart.cpp)
    target_link_libraries(gsb_quickstart PRIVATE gsb_cp)
    target_compile_options(gsb_quickstart PRIVATE
        -Wall -Wextra -Wpedantic -Wshadow -Wold-style-cast
    )

    enable_testing()
    add_test(NAME gsb_deterministic_suite COMMAND gsb_tests)
endif()
