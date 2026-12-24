#pragma once
#include <cstddef>

namespace tinyio::next {

// The usable part of one stack (the guard is not included).
struct Stack {
    std::byte*  bottom = nullptr;  // low end
    std::size_t size   = 0;

    // Where execution starts, since stacks grow downward.
    std::byte* top() const noexcept { return bottom + size; }
};

}  // namespace tinyio::next
