add_executable(redolog_tests test_redolog.cpp)
target_link_libraries(redolog_tests PRIVATE redolog_reader)
target_compile_options(redolog_tests PRIVATE -Wall -Wextra -Wpedantic)
add_test(NAME redolog_tests COMMAND redolog_tests)
