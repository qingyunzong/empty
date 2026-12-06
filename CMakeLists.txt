cmake_minimum_required(VERSION 3.16)
project(smb3_lease_state_machine CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(smb3_lease STATIC
  src/lease_coordinator.cpp
)
target_include_directories(smb3_lease PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_compile_options(smb3_lease PRIVATE
  -Wall
  -Wextra
  -Wconversion
  -Werror
)

add_executable(smb3_lease_tests
  tests/test_lease_state_machine.cpp
)
target_link_libraries(smb3_lease_tests PRIVATE smb3_lease)
target_compile_options(smb3_lease_tests PRIVATE
  -Wall
  -Wextra
  -Wconversion
  -Werror
)

enable_testing()
add_test(NAME smb3_lease_state_machine COMMAND smb3_lease_tests)
