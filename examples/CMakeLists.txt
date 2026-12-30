# ============================================================================
# Examples
# ============================================================================

tinyio_add_example(echo_server echo/echo_server.cpp LIBS tinyio::support)
tinyio_add_example(events events/events.cpp LIBS tinyio::support)
tinyio_add_example(cpu_offload cpu_offload/offload.cpp LIBS tinyio::support)
tinyio_add_example(owner_cache cross_thread/owner_cache.cpp LIBS tinyio::support)
tinyio_add_example(file_scanner file_scanner/file_scanner.cpp LIBS tinyio::support)

if (TINYIO_INSTALL_EXAMPLES)
    message(STATUS "  Examples will be installed to: ${CMAKE_INSTALL_PREFIX}/bin/examples")
endif ()
