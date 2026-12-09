cmake_minimum_required(VERSION 3.20)

project(spirv_validator VERSION 1.0.0 LANGUAGES CXX)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
  set_property(CACHE CMAKE_BUILD_TYPE PROPERTY STRINGS
               Debug Release RelWithDebInfo MinSizeRel)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(GNUInstallDirs)
include(CTest)
include(CMakePackageConfigHelpers)

option(SPIRV_VALIDATOR_BUILD_TESTS "Build the validation test suite" ON)
option(SPIRV_VALIDATOR_BUILD_BENCHMARKS "Build the throughput benchmark" ON)
set(SPIRV_VALIDATOR_SANITIZERS "" CACHE STRING
    "Comma-separated sanitizer list, for example address,undefined")

if(SPIRV_VALIDATOR_SANITIZERS)
  if(MSVC)
    message(FATAL_ERROR "SPIRV_VALIDATOR_SANITIZERS requires a GCC/Clang-like toolchain")
  endif()
  string(REPLACE " " "" _spirv_sanitizers "${SPIRV_VALIDATOR_SANITIZERS}")
  add_compile_options(-fsanitize=${_spirv_sanitizers} -fno-omit-frame-pointer -fno-sanitize-recover=all)
  add_link_options(-fsanitize=${_spirv_sanitizers})
endif()

add_library(spirv_validator src/spirv_validator.cpp)
add_library(spirv_validator::spirv_validator ALIAS spirv_validator)

target_include_directories(spirv_validator
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)
target_compile_features(spirv_validator PUBLIC cxx_std_20)

if(MSVC)
  target_compile_options(spirv_validator PRIVATE /W4 /permissive-)
else()
  target_compile_options(spirv_validator PRIVATE
    -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Wshadow
  )
endif()

if(SPIRV_VALIDATOR_BUILD_TESTS AND BUILD_TESTING)
  add_executable(spirv_validator_tests tests/spirv_validator_tests.cpp)
  target_link_libraries(spirv_validator_tests PRIVATE spirv_validator)
  target_compile_features(spirv_validator_tests PRIVATE cxx_std_20)
  add_test(NAME spirv_validator_tests COMMAND spirv_validator_tests)
endif()

if(SPIRV_VALIDATOR_BUILD_BENCHMARKS)
  add_executable(spirv_validator_bench bench/spirv_validator_bench.cpp)
  target_link_libraries(spirv_validator_bench PRIVATE spirv_validator)
  target_compile_features(spirv_validator_bench PRIVATE cxx_std_20)
endif()

install(TARGETS spirv_validator
  EXPORT spirv_validatorTargets
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(EXPORT spirv_validatorTargets
  NAMESPACE spirv_validator::
  DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/spirv_validator
)

configure_package_config_file(
  cmake/spirv_validatorConfig.cmake.in
  ${CMAKE_CURRENT_BINARY_DIR}/spirv_validatorConfig.cmake
  INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/spirv_validator
)
write_basic_package_version_file(
  ${CMAKE_CURRENT_BINARY_DIR}/spirv_validatorConfigVersion.cmake
  VERSION ${PROJECT_VERSION}
  COMPATIBILITY SameMajorVersion
)
install(FILES
  ${CMAKE_CURRENT_BINARY_DIR}/spirv_validatorConfig.cmake
  ${CMAKE_CURRENT_BINARY_DIR}/spirv_validatorConfigVersion.cmake
  DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/spirv_validator
)
