cmake_minimum_required(VERSION 3.20)
project(lineflow CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(LINEFLOW_BUILD_TESTS "Build LineFlow regression and mutation tests" ON)
option(LINEFLOW_BUILD_EXAMPLES "Build LineFlow command-line decoder" ON)
option(LINEFLOW_SANITIZE "Build with AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
option(LINEFLOW_WERROR "Treat compiler warnings as errors" ON)

add_library(lineflow STATIC
    src/lineflow.cpp
)
add_library(lineflow::lineflow ALIAS lineflow)

target_include_directories(lineflow PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

include(GNUInstallDirs)
install(TARGETS lineflow
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)
install(DIRECTORY include/lineflow
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
    FILES_MATCHING PATTERN "*.hpp"
)

set(lineflow_warning_flags
    -Wall
    -Wextra
    -Wpedantic
    -Wshadow
    -Wconversion
    -Wsign-conversion
    -Wold-style-cast
    -Wnon-virtual-dtor
)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    foreach(warning_flag ${lineflow_warning_flags})
        target_compile_options(lineflow PRIVATE ${warning_flag})
    endforeach()
    if(LINEFLOW_WERROR)
        target_compile_options(lineflow PRIVATE -Werror)
    endif()
endif()

if(LINEFLOW_SANITIZE)
    target_compile_options(lineflow PUBLIC
        -fsanitize=address,undefined
        -fno-omit-frame-pointer
        -fno-sanitize-recover=all
    )
    target_link_options(lineflow PUBLIC
        -fsanitize=address,undefined
    )
endif()

if(LINEFLOW_BUILD_EXAMPLES)
    add_executable(lineflow_decode examples/lineflow_decode.cpp)
    target_link_libraries(lineflow_decode PRIVATE lineflow::lineflow)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        foreach(warning_flag ${lineflow_warning_flags})
            target_compile_options(lineflow_decode PRIVATE ${warning_flag})
        endforeach()
        if(LINEFLOW_WERROR)
            target_compile_options(lineflow_decode PRIVATE -Werror)
        endif()
    endif()
endif()

if(LINEFLOW_BUILD_TESTS)
    enable_testing()

    add_executable(lineflow_tests tests/test_lineflow.cpp)
    target_link_libraries(lineflow_tests PRIVATE lineflow::lineflow)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        foreach(warning_flag ${lineflow_warning_flags})
            target_compile_options(lineflow_tests PRIVATE ${warning_flag})
        endforeach()
        if(LINEFLOW_WERROR)
            target_compile_options(lineflow_tests PRIVATE -Werror)
        endif()
    endif()
    add_test(NAME lineflow_unit_regression COMMAND lineflow_tests)

    add_executable(lineflow_mutation tests/mutation_regression.cpp)
    target_link_libraries(lineflow_mutation PRIVATE lineflow::lineflow)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        foreach(warning_flag ${lineflow_warning_flags})
            target_compile_options(lineflow_mutation PRIVATE ${warning_flag})
        endforeach()
        if(LINEFLOW_WERROR)
            target_compile_options(lineflow_mutation PRIVATE -Werror)
        endif()
    endif()
    add_test(NAME lineflow_mutation_regression COMMAND lineflow_mutation)

    add_executable(lineflow_bench tests/benchmark_lineflow.cpp)
    target_link_libraries(lineflow_bench PRIVATE lineflow::lineflow)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        foreach(warning_flag ${lineflow_warning_flags})
            target_compile_options(lineflow_bench PRIVATE ${warning_flag})
        endforeach()
        if(LINEFLOW_WERROR)
            target_compile_options(lineflow_bench PRIVATE -Werror)
        endif()
    endif()
endif()
