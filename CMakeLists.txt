cmake_minimum_required(VERSION 3.16)
project(ps_7acf014f69 CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

find_package(Threads REQUIRED)

add_library(epoll_state STATIC src/epoll_state.cpp)
target_include_directories(epoll_state PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_compile_options(epoll_state PRIVATE
  -Wall -Wextra -Wconversion -Werror)
target_link_libraries(epoll_state PUBLIC Threads::Threads)

enable_testing()

add_executable(epoll_state_tests tests/test_epoll_state.cpp)
target_compile_options(epoll_state_tests PRIVATE
  -Wall -Wextra -Wconversion -Werror)
target_link_libraries(epoll_state_tests PRIVATE epoll_state)
add_test(NAME epoll_state_tests COMMAND epoll_state_tests)
