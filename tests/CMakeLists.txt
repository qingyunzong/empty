add_executable(chunkio_tests stream_reader_test.cpp)
target_link_libraries(chunkio_tests PRIVATE chunkio)

target_compile_options(chunkio_tests PRIVATE
    -Wall -Wextra -Wpedantic -Wshadow -fno-exceptions -fno-rtti)

if(CHUNKIO_ENABLE_SANITIZERS)
    target_compile_options(chunkio_tests PRIVATE
        -fsanitize=address,undefined
        -fno-sanitize-recover=all
        -fno-omit-frame-pointer)
    target_link_options(chunkio_tests PRIVATE
        -fsanitize=address,undefined
        -fno-sanitize-recover=all)
endif()

add_test(NAME chunkio_tests COMMAND chunkio_tests)
