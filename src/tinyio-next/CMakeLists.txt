if (TINYIO_BUILD_SHARED)
    add_library(tinyio_next SHARED)
else ()
    add_library(tinyio_next STATIC)
endif ()
add_library(tinyio::next ALIAS tinyio_next)

target_sources(tinyio_next
        PRIVATE
        context.S
        context.cpp
        fiber.cpp
        fixed_buffer.cpp
        logging.cpp
        net.cpp
        runtime.cpp
        stack_arena.cpp

        PUBLIC
        FILE_SET HEADERS
        BASE_DIRS "${PROJECT_SOURCE_DIR}/src"
        FILES
        check.hpp
        context.hpp
        fd.hpp
        fiber.hpp
        fiber_list.hpp
        fixed_buffer.hpp
        logging.hpp
        net.hpp
        result.hpp
        uring.hpp
        runtime.hpp
        stack.hpp
        stack_arena.hpp
)

target_compile_features(tinyio_next PUBLIC cxx_std_23)

target_compile_options(tinyio_next PUBLIC
        "$<$<COMPILE_LANGUAGE:CXX>:-fstack-clash-protection>")

target_link_libraries(tinyio_next
        PUBLIC
        tinyio::liburing
        Threads::Threads
        PRIVATE
        "$<BUILD_INTERFACE:tinyio::warnings>")

tinyio_configure_stacktrace(tinyio_next)
