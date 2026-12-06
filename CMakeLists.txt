cmake_minimum_required(VERSION 3.16)
project(ps_7995de0dbc CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_compile_options(-Wall -Wextra -Wconversion -Werror)

add_library(bcfs STATIC
    src/crc32.cpp
    src/btree.cpp
    src/node_store.cpp
    src/journal.cpp
    src/snapshot.cpp
    src/extent_fs.cpp
)
target_include_directories(bcfs PUBLIC include)

add_executable(bcfs_tests
    tests/test_main.cpp
    tests/test_btree.cpp
    tests/test_journal.cpp
    tests/test_snapshot.cpp
    tests/test_recovery.cpp
    tests/test_ring_recovery.cpp
    tests/test_stress.cpp
)
target_include_directories(bcfs_tests PRIVATE tests)
target_link_libraries(bcfs_tests PRIVATE bcfs)

enable_testing()
add_test(NAME bcfs_tests COMMAND bcfs_tests)
