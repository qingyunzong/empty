cmake_minimum_required(VERSION 3.20)
project(webpguard CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(WEBGUARD_BUILD_TESTS "Build webpguard unit and fuzz tests" ON)
option(WEBGUARD_ENABLE_ASAN "Build with AddressSanitizer" OFF)
option(WEBGUARD_ENABLE_UBSAN "Build with UndefinedBehaviorSanitizer" OFF)

add_library(webpguard STATIC
    src/webp_guard.cpp
)
target_include_directories(webpguard PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_compile_options(webpguard PRIVATE
    -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wsign-conversion
)

if(WEBGUARD_ENABLE_ASAN)
    target_compile_options(webpguard PUBLIC -fsanitize=address -fno-omit-frame-pointer)
    target_link_options(webpguard PUBLIC -fsanitize=address)
endif()

if(WEBGUARD_ENABLE_UBSAN)
    target_compile_options(webpguard PUBLIC
        -fsanitize=undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
    target_link_options(webpguard PUBLIC
        -fsanitize=undefined -fno-sanitize-recover=all)
endif()

if(WEBGUARD_BUILD_TESTS)
    enable_testing()

    add_executable(webpguard_tests
        tests/test_webp_guard.cpp
    )
    target_link_libraries(webpguard_tests PRIVATE webpguard)
    target_include_directories(webpguard_tests PRIVATE tests)
    add_test(NAME unit_tests COMMAND webpguard_tests)

    add_executable(webpguard_no_alloc
        tests/test_no_allocations.cpp
    )
    target_link_libraries(webpguard_no_alloc PRIVATE webpguard)
    target_include_directories(webpguard_no_alloc PRIVATE tests)
    add_test(NAME no_allocation_tests COMMAND webpguard_no_alloc)

    add_executable(webpguard_fuzz
        tests/fuzz_driver.cpp
    )
    target_link_libraries(webpguard_fuzz PRIVATE webpguard)
    target_include_directories(webpguard_fuzz PRIVATE tests)
    add_test(NAME fuzz_smoke COMMAND webpguard_fuzz 20000)

    if(WEBGUARD_ENABLE_ASAN)
        set_tests_properties(unit_tests no_allocation_tests fuzz_smoke PROPERTIES
            ENVIRONMENT "ASAN_OPTIONS=detect_leaks=0")
    endif()
endif()
