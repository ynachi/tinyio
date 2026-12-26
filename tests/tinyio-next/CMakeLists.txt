function(tinyio_next_add_test name)
    cmake_parse_arguments(ARG "" "" "LIBS" ${ARGN})
    add_executable(${name} ${ARG_UNPARSED_ARGUMENTS})
    target_link_libraries(${name} PRIVATE tinyio::next ${ARG_LIBS} GTest::gtest GTest::gtest_main tinyio::warnings)
    gtest_discover_tests(${name} DISCOVERY_TIMEOUT 60 PROPERTIES TIMEOUT 120)
endfunction()

tinyio_next_add_test(tinyio_next_low_level_tests
        low_level_test.cpp
        fiber_list_test.cpp
        fixed_buffer_test.cpp
        logging_test.cpp
        net_test.cpp
        runtime_test.cpp
)
