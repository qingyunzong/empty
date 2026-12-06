function(dht_add_test name)
  add_executable(${name} ${ARGN})
  target_link_libraries(${name} PRIVATE dht)
  target_compile_options(${name} PRIVATE
    -Wall -Wextra -Wconversion -Wsign-conversion -pedantic -Werror
  )
  target_include_directories(${name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  add_test(NAME ${name} COMMAND ${name})
endfunction()

dht_add_test(test_hash test_hash.cpp)
dht_add_test(test_layout test_layout.cpp)
dht_add_test(test_dht test_dht.cpp)
dht_add_test(test_rebalance test_rebalance.cpp)
dht_add_test(test_concurrency test_concurrency.cpp)
