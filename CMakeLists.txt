cmake_minimum_required(VERSION 3.16)
project(eigrp_dual LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(eigrp_dual
    src/dual.cpp
    src/simulator.cpp
)
add_library(eigrp::dual ALIAS eigrp_dual)
set_target_properties(eigrp_dual PROPERTIES EXPORT_NAME dual)

target_include_directories(eigrp_dual
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
)
target_compile_features(eigrp_dual PUBLIC cxx_std_17)

include(CTest)
include(CMakePackageConfigHelpers)
if(BUILD_TESTING)
    add_executable(eigrp_dual_tests tests/test_dual.cpp)
    target_link_libraries(eigrp_dual_tests PRIVATE eigrp_dual)
    target_compile_features(eigrp_dual_tests PRIVATE cxx_std_17)
    add_test(NAME eigrp_dual_tests COMMAND eigrp_dual_tests)
endif()

install(TARGETS eigrp_dual EXPORT eigrp_dual_targets
    ARCHIVE DESTINATION lib
    LIBRARY DESTINATION lib
    RUNTIME DESTINATION bin
)
install(DIRECTORY include/ DESTINATION include)
install(EXPORT eigrp_dual_targets
    NAMESPACE eigrp::
    DESTINATION lib/cmake/eigrp_dual
)

configure_package_config_file(
    cmake/eigrp_dualConfig.cmake.in
    "${CMAKE_CURRENT_BINARY_DIR}/eigrp_dualConfig.cmake"
    INSTALL_DESTINATION lib/cmake/eigrp_dual
)
write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/eigrp_dualConfigVersion.cmake"
    VERSION 1.0.0
    COMPATIBILITY SameMajorVersion
)
install(FILES
    "${CMAKE_CURRENT_BINARY_DIR}/eigrp_dualConfig.cmake"
    "${CMAKE_CURRENT_BINARY_DIR}/eigrp_dualConfigVersion.cmake"
    DESTINATION lib/cmake/eigrp_dual
)
