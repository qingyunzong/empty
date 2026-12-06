cmake_minimum_required(VERSION 3.16)
project(ps_30d9f972a9 CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_compile_options(-Wall -Wextra -Wconversion -Werror)

option(WTX_ASAN "Build with AddressSanitizer" OFF)
option(WTX_TSAN "Build with ThreadSanitizer" OFF)
if(WTX_ASAN)
  add_compile_options(-fsanitize=address -fno-omit-frame-pointer)
  add_link_options(-fsanitize=address)
endif()
if(WTX_TSAN)
  add_compile_options(-fsanitize=thread -fno-omit-frame-pointer)
  add_link_options(-fsanitize=thread)
endif()

find_package(Threads REQUIRED)

add_library(wtx STATIC
  src/disk.cpp
  src/engine.cpp
  src/eviction.cpp
  src/reconcile.cpp
)
target_include_directories(wtx PUBLIC include)
target_link_libraries(wtx PUBLIC Threads::Threads)

enable_testing()
foreach(t IN ITEMS test_hazard test_reconcile test_eviction test_stress)
  add_executable(${t} tests/${t}.cpp)
  target_link_libraries(${t} PRIVATE wtx)
  # Tests verify behavior via assert(); keep them active in every build type.
  target_compile_options(${t} PRIVATE -UNDEBUG)
  add_test(NAME ${t} COMMAND ${t})
endforeach()
