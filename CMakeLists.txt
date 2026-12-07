cmake_minimum_required(VERSION 3.16)
project(ps_41441bcbab CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(tensor_sched INTERFACE)
target_include_directories(tensor_sched INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>)

if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" OR CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    target_compile_options(tensor_sched INTERFACE -Wall -Wextra -Wpedantic)
endif()

enable_testing()

add_executable(tensor_sched_tests tests/test_tensor_sched.cpp)
target_link_libraries(tensor_sched_tests PRIVATE tensor_sched)
add_test(NAME tensor_sched_tests COMMAND tensor_sched_tests)

add_executable(two_level_conv_demo examples/two_level_conv_demo.cpp)
target_link_libraries(two_level_conv_demo PRIVATE tensor_sched)

include(GNUInstallDirs)
install(TARGETS tensor_sched
    EXPORT tensor_schedTargets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
install(FILES include/tensor_sched/tensor_sched.hpp
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/tensor_sched)
install(EXPORT tensor_schedTargets
    NAMESPACE tensor_sched::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/tensor_sched)
