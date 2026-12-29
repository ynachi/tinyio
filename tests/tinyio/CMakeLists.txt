tinyio_add_test(tinyio_tests
        low_level_test.cpp
        cross_runtime_test.cpp
        fiber_list_test.cpp
        fixed_buffer_test.cpp
        logging_test.cpp
        net_test.cpp
        result_test.cpp
        runtime_test.cpp
        event_test.cpp
)

tinyio_add_test(argparse_tests
        argparse_test.cpp
        LIBS tinyio::support
)
