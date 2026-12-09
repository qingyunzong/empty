add_executable(mdverify_inspect inspect.cpp)
target_link_libraries(mdverify_inspect PRIVATE mdverify)
# The CLI itself uses iostreams (which may use exceptions internally); the
# embedded library target keeps -fno-exceptions via the mdverify interface.
target_compile_options(mdverify_inspect PRIVATE
    -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wsign-conversion)
