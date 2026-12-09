cmake_minimum_required(VERSION 3.20)
project(ps_b1f12f8d75 VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(Threads REQUIRED)

option(ITSS_ENABLE_SANITIZERS "Build with AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
option(ITSS_BUILD_TESTS "Build the ITSS verifier tests and stress harness" ON)

add_library(itss_verifier STATIC
    src/itss_verifier.cpp
)
add_library(itss::verifier ALIAS itss_verifier)
target_include_directories(itss_verifier PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
)
target_compile_features(itss_verifier PUBLIC cxx_std_20)
target_compile_options(itss_verifier PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Wshadow
    -Wconversion
    -Wsign-conversion
)

if(ITSS_ENABLE_SANITIZERS)
    target_compile_options(itss_verifier PUBLIC
        -fsanitize=address,undefined
        -fno-omit-frame-pointer
        -g
    )
    target_link_options(itss_verifier PUBLIC
        -fsanitize=address,undefined
        -fno-omit-frame-pointer
    )
endif()

add_executable(itss_verify tools/itss_verify.cpp)
target_link_libraries(itss_verify PRIVATE itss::verifier)
target_compile_options(itss_verify PRIVATE -Wall -Wextra -Wpedantic)

if(ITSS_BUILD_TESTS)
    enable_testing()
    add_executable(itss_tests tests/test_itss.cpp)
    target_link_libraries(itss_tests PRIVATE itss::verifier Threads::Threads)
    target_compile_options(itss_tests PRIVATE
        -Wall
        -Wextra
        -Wpedantic
        -Wshadow
    )
    if(ITSS_ENABLE_SANITIZERS)
        target_compile_options(itss_tests PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer -g)
        target_link_options(itss_tests PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    endif()
    add_test(NAME itss_unit_and_stress COMMAND itss_tests)
endif()

include(GNUInstallDirs)
install(TARGETS itss_verifier
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)
install(DIRECTORY include/itss DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
