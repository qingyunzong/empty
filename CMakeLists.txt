cmake_minimum_required(VERSION 3.16)
project(ps_730dc158a4 CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(geneve STATIC src/geneve.cpp)
target_include_directories(geneve PUBLIC include)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(geneve PRIVATE -Wall -Wextra -Wpedantic -Wshadow)
endif()

enable_testing()

add_executable(geneve_tests tests/test_geneve.cpp)
target_link_libraries(geneve_tests PRIVATE geneve)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(geneve_tests PRIVATE -Wall -Wextra -Wpedantic -Wshadow)
endif()

add_test(NAME geneve_tests COMMAND geneve_tests)

include(GNUInstallDirs)
install(TARGETS geneve ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
install(DIRECTORY include/geneve DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
