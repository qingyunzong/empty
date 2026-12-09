add_executable(mdverify_tests
    main.cpp
    test_crc.cpp
    test_superblock.cpp
    test_badblocks.cpp
    test_bitmap.cpp
    test_array_verify.cpp
    test_fuzz.cpp
    test_concurrency.cpp)
target_link_libraries(mdverify_tests PRIVATE mdverify_hardened
                                             Threads::Threads)

if(MDVERIFY_ASAN)
    target_compile_options(mdverify_tests PRIVATE
        -fsanitize=address,undefined -fno-sanitize-recover=all)
    target_link_options(mdverify_tests PRIVATE
        -fsanitize=address,undefined)
endif()
if(MDVERIFY_TSAN)
    target_compile_options(mdverify_tests PRIVATE
        -fsanitize=thread -fno-sanitize-recover=all)
    target_link_options(mdverify_tests PRIVATE -fsanitize=thread)
endif()

add_test(NAME mdverify_tests COMMAND mdverify_tests)
