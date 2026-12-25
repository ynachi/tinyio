#pragma once
// Step 3. What a fiber is, and how it starts and ends.

#include <cstdint>
#include <functional>

#include "tinyio-next/context.hpp"
#include "tinyio-next/stack.hpp"

namespace tinyio::next {

class Runtime;

struct Fiber {
    Context ctx;  // where to continue; valid while not running
    Stack stack;  // fixed for the life of the Runtime
    Runtime* rt = nullptr;
    Fiber* next = nullptr;  // link for the one list this fiber is in
    std::move_only_function<void()> fn;
    std::uint32_t pending_cqes = 0;
    bool done = false;
};

// The entry to give ForgeStack; arg is the Fiber*. Runs fn, sets done, then
// suspends for the last time. noexcept: an exception escaping fn terminates.
void FiberMain(void* arg) noexcept;

}  // namespace tinyio::next
