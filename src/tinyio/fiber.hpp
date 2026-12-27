#pragma once

#include <cstdint>
#include <functional>

#include "tinyio/context.hpp"
#include "tinyio/stack.hpp"

namespace tinyio {

class Runtime;

struct Fiber {
    Context ctx;  // where to continue; valid while not running
    Stack stack;  // fixed for the life of the Runtime
    Runtime* rt = nullptr;
    // link for the one list this fiber is in. A fiber can be in only one list at time
    Fiber* next = nullptr;
    std::move_only_function<void()> fn;
    std::uint32_t pending_cqes = 0;
    bool done = false;
};

// The entry to give ForgeStack; arg is the Fiber*. Runs fn, sets done, then
// suspends for the last time. noexcept: an exception escaping fn terminates.
void FiberMain(void* arg) noexcept;

}  // namespace tinyio
