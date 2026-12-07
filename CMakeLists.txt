cmake_minimum_required(VERSION 3.16)
project(ps_2d28315516 CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(RCU_BUILD_TESTS "Build the tree RCU test suite" ON)
option(RCU_SANITIZE "Build tests with AddressSanitizer and UBSan" OFF)
option(RCU_TSAN "Build tests with ThreadSanitizer" OFF)

find_package(Threads REQUIRED)

add_library(tree_rcu STATIC src/tree_rcu.cpp)
target_include_directories(tree_rcu
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_compile_options(tree_rcu PRIVATE
    -Wall -Wextra -Wconversion -Werror
)
target_link_libraries(tree_rcu PUBLIC Threads::Threads)

if(RCU_SANITIZE)
    target_compile_options(tree_rcu PRIVATE
        -fsanitize=address,undefined -fno-omit-frame-pointer
    )
elseif(RCU_TSAN)
    target_compile_options(tree_rcu PRIVATE
        -fsanitize=thread -fno-omit-frame-pointer
    )
endif()

if(RCU_BUILD_TESTS)
    enable_testing()

    add_executable(test_tree_rcu tests/test_tree_rcu.cpp)
    target_link_libraries(test_tree_rcu PRIVATE tree_rcu)
    target_compile_options(test_tree_rcu PRIVATE
        -Wall -Wextra -Wconversion -Werror
    )

    if(RCU_SANITIZE)
        target_compile_options(test_tree_rcu PRIVATE
            -fsanitize=address,undefined -fno-omit-frame-pointer
        )
        target_link_options(test_tree_rcu PRIVATE
            -fsanitize=address,undefined
        )
    elseif(RCU_TSAN)
        target_compile_options(test_tree_rcu PRIVATE
            -fsanitize=thread -fno-omit-frame-pointer
        )
        target_link_options(test_tree_rcu PRIVATE -fsanitize=thread)
    endif()

    add_test(NAME tree_rcu_suite COMMAND test_tree_rcu)
endif()
