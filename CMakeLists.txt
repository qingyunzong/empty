cmake_minimum_required(VERSION 3.16)
project(gsb_three_tier_storage LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

find_package(Threads REQUIRED)

add_library(gsb_storage STATIC src/storage_manager.cpp)
add_library(gsb::storage ALIAS gsb_storage)
target_include_directories(gsb_storage PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)
target_link_libraries(gsb_storage PUBLIC Threads::Threads)
target_compile_options(gsb_storage PRIVATE
  -Wall -Wextra -Wconversion -Werror)

include(GNUInstallDirs)
install(TARGETS gsb_storage
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(DIRECTORY include/
  DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})

enable_testing()

function(gsb_add_test_executable target_name source_file)
  add_executable(${target_name} ${source_file})
  target_link_libraries(${target_name} PRIVATE gsb_storage)
  target_compile_options(${target_name} PRIVATE
    -Wall -Wextra -Wconversion -Werror)
  add_test(NAME ${target_name} COMMAND ${target_name})
  set_tests_properties(${target_name} PROPERTIES
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
    TIMEOUT 90)
endfunction()

gsb_add_test_executable(test_budget_pipeline tests/test_budget_pipeline.cpp)
gsb_add_test_executable(test_dedup_pin tests/test_dedup_pin.cpp)
gsb_add_test_executable(test_raw_barrier tests/test_raw_barrier.cpp)
gsb_add_test_executable(test_failure_cancel tests/test_failure_cancel.cpp)

add_executable(pipeline_demo examples/pipeline_demo.cpp)
target_link_libraries(pipeline_demo PRIVATE gsb_storage)
target_compile_options(pipeline_demo PRIVATE
  -Wall -Wextra -Wconversion -Werror)
add_test(NAME pipeline_demo_smoke COMMAND pipeline_demo)
set_tests_properties(pipeline_demo_smoke PROPERTIES
  WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
  TIMEOUT 30)
