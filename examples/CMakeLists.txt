# ============================================================================
# Examples
# ============================================================================

add_executable(01_hello 01_hello.cpp)
target_link_libraries(01_hello PRIVATE tinyio::tinyio tinyio::warnings)

add_custom_target(examples DEPENDS 01_hello)

if (TINYIO_INSTALL_EXAMPLES)
    install(TARGETS 01_hello
            RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}/examples")

    message(STATUS "  Examples will be installed to: ${CMAKE_INSTALL_PREFIX}/bin/examples")
endif ()
