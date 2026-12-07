cmake_minimum_required(VERSION 3.16)
project(ewah64 VERSION 1.0.0 LANGUAGES CXX)

add_library(ewah64 INTERFACE)
add_library(ewah64::ewah64 ALIAS ewah64)
target_include_directories(ewah64 INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>)
target_compile_features(ewah64 INTERFACE cxx_std_17)

option(EWAH64_BUILD_TESTS "Build EWAH64 tests" ON)

if(EWAH64_BUILD_TESTS)
    enable_testing()
    add_executable(ewah64_tests tests/test_ewah64.cpp)
    target_link_libraries(ewah64_tests PRIVATE ewah64::ewah64)
    target_compile_features(ewah64_tests PRIVATE cxx_std_17)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
        target_compile_options(ewah64_tests PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    add_test(NAME ewah64_tests COMMAND ewah64_tests)
endif()

include(GNUInstallDirs)
install(TARGETS ewah64 EXPORT ewah64Targets)
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(EXPORT ewah64Targets
    FILE ewah64Targets.cmake
    NAMESPACE ewah64::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/ewah64)
