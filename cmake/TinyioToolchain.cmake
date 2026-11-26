# Build tools and toolchain probes. Included from the top-level CMakeLists.txt;
# the tool settings run at include time so they land in the directory scope
# every target is defined in.

# ccache and mold only when tinyio is the project being built: a parent
# project that pulls tinyio in picks its own launcher and linker.
if (PROJECT_IS_TOP_LEVEL)
    find_program(TINYIO_CCACHE ccache)
    if (TINYIO_CCACHE AND NOT CMAKE_CXX_COMPILER_LAUNCHER)
        set(CMAKE_C_COMPILER_LAUNCHER "${TINYIO_CCACHE}")
        set(CMAKE_CXX_COMPILER_LAUNCHER "${TINYIO_CCACHE}")
    endif ()
    find_program(TINYIO_MOLD mold)
    if (TINYIO_MOLD)
        add_link_options(-fuse-ld=mold)
    endif ()
endif ()

if (TINYIO_CLANG_TIDY)
    find_program(TINYIO_CLANG_TIDY_EXE NAMES clang-tidy)
    if (TINYIO_CLANG_TIDY_EXE)
        set(CMAKE_CXX_CLANG_TIDY "${TINYIO_CLANG_TIDY_EXE}")
        message(STATUS "clang-tidy enabled: ${TINYIO_CLANG_TIDY_EXE}")
    else ()
        message(WARNING "clang-tidy requested but not found")
    endif ()
endif ()

# tinyio_configure_stacktrace(<target>)
#
# Fatal aborts print a stack trace. tinyio prefers std::stacktrace (C++23)
# and falls back to POSIX backtrace_symbols_fd() when the standard library
# does not offer linkable runtime support (for example GCC 15 headers paired
# with a GCC 16 runtime).
#
# The probe below compiles *and links* a program that uses std::stacktrace
# (trying bare linkage first, then -lstdc++exp for GCC/libstdc++), setting
# TINYIO_HAVE_STD_STACKTRACE privately on <target> so it never leaks reserved
# standard macros into consumer builds.
include(CheckCXXSourceCompiles)

function(tinyio_configure_stacktrace target)
    # The answer depends on the headers and on the runtime the probe links
    # against, so re-probe whenever the compiler changes.
    set(_compiler_id "${CMAKE_CXX_COMPILER_ID}-${CMAKE_CXX_COMPILER_VERSION}")
    if (DEFINED TINYIO_HAS_STD_STACKTRACE AND
            NOT "${TINYIO_STACKTRACE_COMPILER}" STREQUAL "${_compiler_id}")
        unset(TINYIO_HAS_STD_STACKTRACE CACHE)
        unset(TINYIO_HAS_STD_STACKTRACE_EXP CACHE)
    endif ()

    set(CMAKE_CXX_STANDARD 23)
    set(CMAKE_CXX_STANDARD_REQUIRED ON)
    set(_probe_src "
#include <stacktrace>
int main() {
  const auto trace = std::stacktrace::current();
  return trace.size() > 0 ? 0 : 0;
}
")
    check_cxx_source_compiles("${_probe_src}" TINYIO_HAS_STD_STACKTRACE)

    if (NOT TINYIO_HAS_STD_STACKTRACE)
        set(_saved_libs "${CMAKE_REQUIRED_LIBRARIES}")
        set(CMAKE_REQUIRED_LIBRARIES "stdc++exp")
        check_cxx_source_compiles("${_probe_src}" TINYIO_HAS_STD_STACKTRACE_EXP)
        set(CMAKE_REQUIRED_LIBRARIES "${_saved_libs}")
    endif ()

    set(TINYIO_STACKTRACE_COMPILER "${_compiler_id}" CACHE INTERNAL
            "compiler the std::stacktrace probe ran with")

    if (TINYIO_HAS_STD_STACKTRACE)
        message(STATUS "std::stacktrace: usable")
        target_compile_definitions(${target} PRIVATE "TINYIO_HAVE_STD_STACKTRACE=1")
    elseif (TINYIO_HAS_STD_STACKTRACE_EXP)
        message(STATUS "std::stacktrace: usable (via -lstdc++exp)")
        target_compile_definitions(${target} PRIVATE "TINYIO_HAVE_STD_STACKTRACE=1")
        target_link_libraries(${target} PRIVATE stdc++exp)
    else ()
        message(STATUS "std::stacktrace: not linkable, using execinfo backtrace fallback")
        target_compile_definitions(${target} PRIVATE "TINYIO_HAVE_STD_STACKTRACE=0")
    endif ()
endfunction()
