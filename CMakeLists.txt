cmake_minimum_required(VERSION 3.16)
project(ps_25630fad4d CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_library(mplstp_psc STATIC src/psc_codec.cpp src/psc_fsm.cpp)
target_include_directories(mplstp_psc PUBLIC include)
target_compile_options(mplstp_psc PRIVATE -Wall -Wextra -Wpedantic -Werror)

enable_testing()
add_executable(psc_tests tests/test_psc.cpp)
target_link_libraries(psc_tests PRIVATE mplstp_psc)
target_compile_options(psc_tests PRIVATE -Wall -Wextra -Wpedantic -Werror)
add_test(NAME psc_tests COMMAND psc_tests)
