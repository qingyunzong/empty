add_executable(dm_integrity_tests
    main.cpp
    test_crypto.cpp
    test_layout.cpp
    test_journal.cpp
    test_integrity.cpp
)

target_link_libraries(dm_integrity_tests PRIVATE dm_integrity)

add_test(NAME dm_integrity_tests COMMAND dm_integrity_tests)
