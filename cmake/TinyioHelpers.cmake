# tinyio_add_test(<name> <source>... [LIBS <lib>...]): one gtest executable,
# registered with ctest.
function(tinyio_add_test name)
    cmake_parse_arguments(ARG "" "" "LIBS" ${ARGN})
    add_executable(${name} ${ARG_UNPARSED_ARGUMENTS})
    target_link_libraries(${name} PRIVATE tinyio::tinyio ${ARG_LIBS} GTest::gtest GTest::gtest_main tinyio::warnings)
    gtest_discover_tests(${name} DISCOVERY_TIMEOUT 60 PROPERTIES TIMEOUT 120)
endfunction()

# tinyio_add_example(<name> <source>... [LIBS <lib>...]): one example
# executable, attached to the `examples` target and installed when
# TINYIO_INSTALL_EXAMPLES is enabled.
function(tinyio_add_example name)
    cmake_parse_arguments(ARG "" "" "LIBS" ${ARGN})
    add_executable(${name} ${ARG_UNPARSED_ARGUMENTS})
    target_link_libraries(${name} PRIVATE tinyio::tinyio ${ARG_LIBS} tinyio::warnings)
    if (NOT TARGET examples)
        add_custom_target(examples)
    endif ()
    add_dependencies(examples ${name})
    if (TINYIO_INSTALL_EXAMPLES)
        install(TARGETS ${name}
                RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}/examples")
    endif ()
endfunction()
