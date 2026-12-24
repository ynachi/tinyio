add_executable(tinyio_next_low_level_test
        low_level_test.cpp
)

target_link_libraries(tinyio_next_low_level_test
        PRIVATE
        tinyio::next
        tinyio::warnings
)

add_test(NAME tinyio_next_low_level_test COMMAND tinyio_next_low_level_test)
set_tests_properties(tinyio_next_low_level_test PROPERTIES TIMEOUT 120)
