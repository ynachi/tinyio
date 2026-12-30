# ============================================================================
# Examples
# ============================================================================

tinyio_add_example(EchoServer echo/echo_server.cpp LIBS tinyio::support)
tinyio_add_example(Events events/events.cpp LIBS tinyio::support)

if (TINYIO_INSTALL_EXAMPLES)
    message(STATUS "  Examples will be installed to: ${CMAKE_INSTALL_PREFIX}/bin/examples")
endif ()
