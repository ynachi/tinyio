#pragma once
// Step 3. What a fiber is, and how it starts and ends.

#include "context.hpp"
#include "stack.hpp"

#include <functional>

namespace tinyio::next {

class Runtime;

struct Fiber {
    Context  ctx;             // where to continue; valid while not running
    Stack    stack;           // fixed for the life of the Runtime
    Runtime* rt   = nullptr;
    Fiber*   next = nullptr;  // link for the one list this fiber is in
    std::move_only_function<void()> fn;
    bool     done = false;
};

// The entry to give forge_stack; arg is the Fiber*. Runs fn, sets done, then
// suspends for the last time. noexcept: an exception escaping fn terminates.
void fiber_main(void* arg) noexcept;

}  // namespace tinyio::next
