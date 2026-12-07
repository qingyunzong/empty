add_executable(alerteng_tests
  test_framework.cpp
  test_state_machine.cpp
  test_staleness.cpp
  test_routing.cpp
  test_silence_inhibit.cpp
  test_matchers.cpp
)
target_link_libraries(alerteng_tests PRIVATE alerteng)
target_compile_options(alerteng_tests PRIVATE -Wall -Wextra -Wpedantic)
add_test(NAME alerteng_tests COMMAND alerteng_tests)
