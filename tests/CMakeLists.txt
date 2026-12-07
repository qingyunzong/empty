function(su_add_test target source)
    add_executable(${target} ${source} test_util.cpp)
    target_link_libraries(${target} PRIVATE seccomp_unotify)
    target_compile_options(${target} PRIVATE
        -Wall
        -Wextra
        -Wconversion
        -Werror
    )
    add_test(NAME ${target} COMMAND ${target})
    set_tests_properties(${target} PROPERTIES TIMEOUT 120)
    add_dependencies(check ${target})
endfunction()

su_add_test(su_test_state_machine test_state_machine.cpp)
su_add_test(su_test_kernel_kill test_kernel_kill.cpp)
su_add_test(su_test_kernel_addfd test_kernel_addfd.cpp)
su_add_test(su_test_kernel_shutdown test_kernel_shutdown.cpp)
su_add_test(su_test_kernel_abort test_kernel_abort.cpp)
