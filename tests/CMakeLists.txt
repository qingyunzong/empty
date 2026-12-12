add_executable(test_basic test_basic.cpp)
target_link_libraries(test_basic PRIVATE segdir)
add_test(NAME basic COMMAND test_basic)

add_executable(test_recovery test_recovery.cpp)
target_link_libraries(test_recovery PRIVATE segdir)
add_test(NAME recovery COMMAND test_recovery)

add_executable(test_stress test_stress.cpp)
target_link_libraries(test_stress PRIVATE segdir)
add_test(NAME stress COMMAND test_stress)
