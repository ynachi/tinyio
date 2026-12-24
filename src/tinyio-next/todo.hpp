#pragma once
// Delete this file once nothing uses it.
#include <cstdio>
#include <cstdlib>

namespace tinyio::next {

[[noreturn]] inline void todo(const char* what) {
    std::fprintf(stderr, "not implemented: %s\n", what);
    std::abort();
}

}  // namespace tinyio::next
