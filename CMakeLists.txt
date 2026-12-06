cmake_minimum_required(VERSION 3.16)
project(ps_85b75e64a6 CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type" FORCE)
endif()

add_library(hammer2_core STATIC
    src/sha256.cpp
    src/blockref.cpp
    src/freemap.cpp
    src/tree.cpp
    src/diff.cpp
    src/superblock.cpp
    src/volume.cpp
)

target_include_directories(hammer2_core PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)

target_compile_options(hammer2_core PRIVATE
    -Wall
    -Wextra
    -Wconversion
    -Werror
    -Wpedantic
)

add_executable(hammer2_tests
    tests/test_hammer2.cpp
)

target_link_libraries(hammer2_tests PRIVATE hammer2_core)
target_compile_options(hammer2_tests PRIVATE
    -Wall
    -Wextra
    -Wconversion
    -Werror
    -Wpedantic
)

enable_testing()
add_test(NAME hammer2_tests COMMAND hammer2_tests)

include(GNUInstallDirs)
install(TARGETS hammer2_core
    ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}"
    LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}"
    RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
)
install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/include/hammer2"
    DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}"
)
