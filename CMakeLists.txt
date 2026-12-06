cmake_minimum_required(VERSION 3.16)
project(graphopt VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(graphopt
    src/graph.cpp
    src/shape_inference.cpp
    src/evaluator.cpp
    src/optimizer.cpp
)

target_include_directories(graphopt
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
)

target_compile_options(graphopt PRIVATE
    -Wall
    -Wextra
    -Wconversion
    -Werror
)

include(CTest)
if(BUILD_TESTING)
    add_executable(graphopt_tests tests/test_graphopt.cpp)
    target_link_libraries(graphopt_tests PRIVATE graphopt)
    target_compile_options(graphopt_tests PRIVATE
        -Wall
        -Wextra
        -Wconversion
        -Werror
    )
    add_test(NAME graphopt_tests COMMAND graphopt_tests)
endif()

install(TARGETS graphopt EXPORT graphoptTargets)
install(DIRECTORY include/ DESTINATION include)
install(EXPORT graphoptTargets
    FILE graphoptTargets.cmake
    NAMESPACE graphopt::
    DESTINATION lib/cmake/graphopt
)
