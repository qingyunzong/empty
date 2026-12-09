cmake_minimum_required(VERSION 3.16)
project(segment_journal CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(SJ_ENABLE_SANITIZERS "Build tests with ASan/UBSan/TSan" OFF)
option(SJ_TSAN "Use ThreadSanitizer instead of ASan/UBSan" OFF)

add_library(segment_journal INTERFACE)
target_include_directories(segment_journal
                           INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_features(segment_journal INTERFACE cxx_std_20)

add_executable(test_deterministic tests/test_deterministic.cpp)
target_link_libraries(test_deterministic PRIVATE segment_journal)
target_include_directories(test_deterministic PRIVATE tests)

add_executable(test_powerloss tests/test_powerloss.cpp)
target_link_libraries(test_powerloss PRIVATE segment_journal)
target_include_directories(test_powerloss PRIVATE tests)
find_package(Threads REQUIRED)
target_link_libraries(test_powerloss PRIVATE Threads::Threads)

set(SJ_WARNINGS -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wsign-conversion)
foreach(target test_deterministic test_powerloss)
    target_compile_options(${target} PRIVATE ${SJ_WARNINGS})
endforeach()

if(SJ_ENABLE_SANITIZERS)
    if(SJ_TSAN)
        set(SJ_SAN_FLAGS -fsanitize=thread -g -O1)
    else()
        set(SJ_SAN_FLAGS -fsanitize=address,undefined -g -O1
                         -fno-omit-frame-pointer)
    endif()
    foreach(target test_deterministic test_powerloss)
        target_compile_options(${target} PRIVATE ${SJ_SAN_FLAGS})
        target_link_options(${target} PRIVATE ${SJ_SAN_FLAGS})
    endforeach()
endif()

enable_testing()
add_test(NAME deterministic COMMAND test_deterministic)
add_test(NAME powerloss COMMAND test_powerloss 60)
