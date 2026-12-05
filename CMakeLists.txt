cmake_minimum_required(VERSION 3.16)
project(srtp_gateway LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

set(SRTP_WARNING_FLAGS
    -Wall
    -Wextra
    -Wconversion
    -Werror
    -Wpedantic)

add_library(srtp_core STATIC
  src/aes128.cpp
  src/sha1.cpp
  src/hmac_sha1.cpp
  src/kdf.cpp
  src/index_estimate.cpp
  src/key_ring.cpp
  src/gateway.cpp
)

target_include_directories(srtp_core PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/include)

target_compile_options(srtp_core PRIVATE ${SRTP_WARNING_FLAGS})

include(GNUInstallDirs)
install(TARGETS srtp_core
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(DIRECTORY include/srtp DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})

option(SRTP_BUILD_TESTS "Build SRTP test suite" ON)
if(SRTP_BUILD_TESTS)
  enable_testing()
  add_executable(srtp_tests
    tests/main.cpp
    tests/test_crypto_vectors.cpp
    tests/test_index.cpp
    tests/test_replay.cpp
    tests/test_integration.cpp
  )
  target_link_libraries(srtp_tests PRIVATE srtp_core)
  target_compile_options(srtp_tests PRIVATE ${SRTP_WARNING_FLAGS})
  add_test(NAME srtp_tests COMMAND $<TARGET_FILE:srtp_tests>)

  add_executable(srtp_demo examples/srtp_demo.cpp)
  target_link_libraries(srtp_demo PRIVATE srtp_core)
  target_compile_options(srtp_demo PRIVATE ${SRTP_WARNING_FLAGS})
  add_test(NAME srtp_demo COMMAND $<TARGET_FILE:srtp_demo>)
endif()
