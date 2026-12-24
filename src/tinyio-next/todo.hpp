#pragma once
// Delete this file once nothing uses it.
#include <cstdio>
#include <cstdlib>

[[noreturn]] inline void todo(const char* what) {
    std::fprintf(stderr, "not implemented: %s\n", what);
    std::abort();
}
