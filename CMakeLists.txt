cmake_minimum_required(VERSION 3.16)
project(ps_a3b1d7bf1f LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(cow_omap_spaceman
    src/omap_spaceman.cpp
)
add_library(cowfs::omap_spaceman ALIAS cow_omap_spaceman)
set_target_properties(cow_omap_spaceman PROPERTIES EXPORT_NAME omap_spaceman)

target_include_directories(cow_omap_spaceman
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
)
target_compile_features(cow_omap_spaceman PUBLIC cxx_std_17)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(cow_omap_spaceman PRIVATE
        -Wall -Wextra -Wconversion -Werror
    )
elseif(MSVC)
    target_compile_options(cow_omap_spaceman PRIVATE /W4 /WX)
endif()

include(CTest)
if(BUILD_TESTING)
    add_executable(cow_omap_spaceman_tests
        tests/test_omap_spaceman.cpp
    )
    target_link_libraries(cow_omap_spaceman_tests PRIVATE cow_omap_spaceman)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(cow_omap_spaceman_tests PRIVATE
            -Wall -Wextra -Wconversion -Werror
        )
    elseif(MSVC)
        target_compile_options(cow_omap_spaceman_tests PRIVATE /W4 /WX)
    endif()
    add_test(NAME cow_omap_spaceman_tests
             COMMAND cow_omap_spaceman_tests)
endif()

include(GNUInstallDirs)
install(TARGETS cow_omap_spaceman
        EXPORT cow_omap_spaceman_targets
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(DIRECTORY include/
        DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(EXPORT cow_omap_spaceman_targets
        NAMESPACE cowfs::
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/cow_omap_spaceman)
