cmake_minimum_required(VERSION 3.16)
project(ps_fe9dbe5497 CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

add_library(spatial_hilbert STATIC
  src/spatial_hilbert.cpp
)
target_include_directories(spatial_hilbert PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_compile_features(spatial_hilbert PUBLIC cxx_std_17)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(spatial_hilbert PRIVATE
    -Wall -Wextra -Wconversion -Werror
    -Wpedantic
  )
endif()

enable_testing()

add_executable(test_spatial_hilbert
  tests/test_spatial_hilbert.cpp
)
target_link_libraries(test_spatial_hilbert PRIVATE spatial_hilbert)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(test_spatial_hilbert PRIVATE
    -Wall -Wextra -Wconversion -Werror
    -Wpedantic
  )
endif()
add_test(NAME spatial_hilbert_tests COMMAND test_spatial_hilbert)

add_executable(hilbert_demo
  examples/demo.cpp
)
target_link_libraries(hilbert_demo PRIVATE spatial_hilbert)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(hilbert_demo PRIVATE
    -Wall -Wextra -Wconversion -Werror
    -Wpedantic
  )
endif()
