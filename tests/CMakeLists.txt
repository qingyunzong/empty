add_executable(amqplite_tests
    main.cpp
    test_frame.cpp
    test_routing.cpp
    test_broker.cpp)
target_link_libraries(amqplite_tests PRIVATE amqplite)
target_include_directories(amqplite_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(amqplite_tests PRIVATE
    -Wall -Wextra -Wconversion -Werror -Wpedantic)
add_test(NAME amqplite_tests COMMAND amqplite_tests)
