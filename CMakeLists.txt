cmake_minimum_required(VERSION 3.16)
project(mrt_audit CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(mrt_audit INTERFACE)
target_include_directories(mrt_audit INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)
target_compile_features(mrt_audit INTERFACE cxx_std_20)

option(MRT_AUDIT_SANITIZE "Build tests/bench with ASan + UBSan" OFF)
if(MRT_AUDIT_SANITIZE)
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer
                        -g -O1)
    add_link_options(-fsanitize=address,undefined)
endif()

add_executable(mrt_audit_cli src/mrt_audit_cli.cpp)
target_link_libraries(mrt_audit_cli PRIVATE mrt_audit)

enable_testing()
add_executable(test_mrt_audit tests/test_mrt_audit.cpp)
target_link_libraries(test_mrt_audit PRIVATE mrt_audit)
add_test(NAME unit COMMAND test_mrt_audit)

add_executable(bench_throughput benchmarks/bench_throughput.cpp)
target_link_libraries(bench_throughput PRIVATE mrt_audit)

add_executable(fuzz_stress fuzz/fuzz_stress.cpp)
target_link_libraries(fuzz_stress PRIVATE mrt_audit)
find_package(Threads REQUIRED)
target_link_libraries(fuzz_stress PRIVATE Threads::Threads)
add_test(NAME fuzz_stress COMMAND fuzz_stress)

add_executable(embed_example examples/embed_example.cpp)
target_link_libraries(embed_example PRIVATE mrt_audit)
