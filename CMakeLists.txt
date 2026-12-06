cmake_minimum_required(VERSION 3.16)
project(rtcp_xr LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(rtcp_xr
    src/rtcp_xr.cpp
)
add_library(rtcp_xr::rtcp_xr ALIAS rtcp_xr)
target_compile_features(rtcp_xr PUBLIC cxx_std_17)

target_include_directories(rtcp_xr
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
)

target_compile_options(rtcp_xr PRIVATE
    -Wall
    -Wextra
    -Wconversion
    -Werror
)

include(CTest)
if(BUILD_TESTING)
    add_executable(rtcp_xr_tests tests/test_rtcp_xr.cpp)
    target_link_libraries(rtcp_xr_tests PRIVATE rtcp_xr)
    target_compile_options(rtcp_xr_tests PRIVATE
        -Wall
        -Wextra
        -Wconversion
        -Werror
    )
    add_test(NAME rtcp_xr_tests COMMAND rtcp_xr_tests)
endif()
