cmake_minimum_required(VERSION 3.16)
project(ps_dea3ade88f CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

# Embeddable ZIL core library (standard library only).
add_library(zil_core STATIC
  src/zil.cpp
)
target_include_directories(zil_core PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_compile_options(zil_core PRIVATE
  -Wall -Wextra -Wconversion -Werror
)
set_target_properties(zil_core PROPERTIES POSITION_INDEPENDENT_CODE ON)

# End-to-end coverage for the mandated scenarios.
enable_testing()
add_executable(zil_tests
  tests/test_zil.cpp
)
target_link_libraries(zil_tests PRIVATE zil_core)
target_compile_options(zil_tests PRIVATE
  -Wall -Wextra -Wconversion -Werror
)
add_test(NAME zil_tests COMMAND zil_tests)

# Runnable embedding example (also exercised by CTest).
add_executable(zil_quickstart
  examples/quickstart.cpp
)
target_link_libraries(zil_quickstart PRIVATE zil_core)
target_compile_options(zil_quickstart PRIVATE
  -Wall -Wextra -Wconversion -Werror
)
add_test(NAME zil_quickstart COMMAND zil_quickstart)
