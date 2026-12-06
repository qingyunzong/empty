cmake_minimum_required(VERSION 3.16)
project(reduction_scheduler VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(Threads REQUIRED)

add_library(reduction_scheduler src/scheduler.cpp)
add_library(reduction_scheduler::reduction_scheduler ALIAS reduction_scheduler)
target_include_directories(
    reduction_scheduler
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
)
target_link_libraries(reduction_scheduler PUBLIC Threads::Threads)
target_compile_options(
    reduction_scheduler
    PRIVATE
        -Wall
        -Wextra
        -Wconversion
        -Werror
)

include(CTest)
if(BUILD_TESTING)
    add_executable(scheduler_tests tests/scheduler_tests.cpp)
    target_link_libraries(scheduler_tests PRIVATE reduction_scheduler)
    target_compile_options(
        scheduler_tests
        PRIVATE
            -Wall
            -Wextra
            -Wconversion
            -Werror
    )
    add_test(NAME scheduler_tests COMMAND scheduler_tests)
    set_tests_properties(scheduler_tests PROPERTIES TIMEOUT 30)
endif()

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

install(
    TARGETS reduction_scheduler
    EXPORT reduction_scheduler_targets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)
install(
    DIRECTORY include/
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
)
install(
    EXPORT reduction_scheduler_targets
    FILE reduction_schedulerTargets.cmake
    NAMESPACE reduction_scheduler::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/reduction_scheduler
)

configure_package_config_file(
    cmake/reduction_schedulerConfig.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/reduction_schedulerConfig.cmake
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/reduction_scheduler
)
write_basic_package_version_file(
    ${CMAKE_CURRENT_BINARY_DIR}/reduction_schedulerConfigVersion.cmake
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMajorVersion
)
install(
    FILES
        ${CMAKE_CURRENT_BINARY_DIR}/reduction_schedulerConfig.cmake
        ${CMAKE_CURRENT_BINARY_DIR}/reduction_schedulerConfigVersion.cmake
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/reduction_scheduler
)
