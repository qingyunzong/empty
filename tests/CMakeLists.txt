add_executable(drbdal_tests
    test_main.cpp
    test_crc32c.cpp
    test_bitmap.cpp
    test_transaction_log.cpp
    test_al_cache.cpp
    test_file_storage.cpp
    test_sync_protocol.cpp
)
target_link_libraries(drbdal_tests PRIVATE drbdal)
target_compile_options(drbdal_tests PRIVATE
    -Wall -Wextra -Wconversion -Wpedantic -Werror)
target_compile_features(drbdal_tests PRIVATE cxx_std_17)
add_test(NAME drbdal_tests COMMAND drbdal_tests)
