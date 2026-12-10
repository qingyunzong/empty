cmake_minimum_required(VERSION 3.16)
project(tacacspp LANGUAGES CXX)

option(TACACSPP_ASAN "Build with AddressSanitizer/UBSan" OFF)
option(TACACSPP_FUZZ "Build libFuzzer harness" OFF)
option(TACACSPP_FUZZ_STANDALONE "Build standalone fuzz driver (no libFuzzer)" ON)

add_library(tacacspp
    src/crypto.cpp
    src/body_parser.cpp
    src/decoder.cpp
    src/encoder.cpp)
target_include_directories(tacacspp PUBLIC include)
target_include_directories(tacacspp PRIVATE src)
target_compile_features(tacacspp PUBLIC cxx_std_20)
target_compile_options(tacacspp PRIVATE -Wall -Wextra -Wpedantic)

if(TACACSPP_ASAN)
    target_compile_options(tacacspp PUBLIC -fsanitize=address,undefined
        -fno-omit-frame-pointer)
    target_link_options(tacacspp PUBLIC -fsanitize=address,undefined)
endif()

enable_testing()

add_executable(tacacspp_tests tests/test_main.cpp)
target_link_libraries(tacacspp_tests PRIVATE tacacspp)
target_include_directories(tacacspp_tests PRIVATE src)
target_compile_options(tacacspp_tests PRIVATE -Wall -Wextra -Wpedantic)
add_test(NAME tacacspp_tests COMMAND tacacspp_tests)

add_executable(tacacspp_bench bench/bench.cpp)
target_link_libraries(tacacspp_bench PRIVATE tacacspp)
target_compile_options(tacacspp_bench PRIVATE -Wall -Wextra -Wpedantic)

if(TACACSPP_FUZZ)
    add_executable(tacacspp_fuzz fuzz/fuzz_stream.cpp)
    target_link_libraries(tacacspp_fuzz PRIVATE tacacspp)
    target_compile_definitions(tacacspp_fuzz PRIVATE TACACSPP_LIBFUZZER=1)
    target_compile_options(tacacspp_fuzz PRIVATE -fsanitize=fuzzer,address,undefined
        -fno-omit-frame-pointer)
    target_link_options(tacacspp_fuzz PRIVATE -fsanitize=fuzzer,address,undefined)
elseif(TACACSPP_FUZZ_STANDALONE)
    add_executable(tacacspp_fuzz fuzz/fuzz_stream.cpp)
    target_link_libraries(tacacspp_fuzz PRIVATE tacacspp)
    target_compile_options(tacacspp_fuzz PRIVATE -fsanitize=address,undefined
        -fno-omit-frame-pointer)
    target_link_options(tacacspp_fuzz PRIVATE -fsanitize=address,undefined)
endif()
