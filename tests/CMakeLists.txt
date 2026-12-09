add_executable(ringlog_unit_tests test_ringlog.cpp)
target_link_libraries(ringlog_unit_tests PRIVATE ringlog_core)
target_include_directories(ringlog_unit_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_compile_options(ringlog_unit_tests PRIVATE -Wall -Wextra -Wpedantic)

add_executable(ringlog_crash_sim crash_sim.cpp)
target_link_libraries(ringlog_crash_sim PRIVATE ringlog_core)
target_include_directories(ringlog_crash_sim PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_compile_options(ringlog_crash_sim PRIVATE -Wall -Wextra -Wpedantic)

if(RINGLOG_ENABLE_TSAN)
    target_compile_options(ringlog_unit_tests PRIVATE -fsanitize=thread -g -O1)
    target_compile_options(ringlog_crash_sim PRIVATE -fsanitize=thread -g -O1)
endif()

add_test(NAME ringlog_unit COMMAND ringlog_unit_tests)
add_test(NAME ringlog_concurrent_reclaim COMMAND ringlog_unit_tests --concurrency)
add_test(
    NAME ringlog_crash_sim
    COMMAND ringlog_crash_sim --rounds 80 --seed 20261209
)
add_test(
    NAME ringlog_file_crash_sim
    COMMAND ringlog_crash_sim --backend file --rounds 30 --seed 918273
)
