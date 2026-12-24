#include "fiber.hpp"

#include "runtime.hpp"

#include <utility>

void fiber_main(void* arg) noexcept {
    auto* f = static_cast<Fiber*>(arg);
    context_started(f->ctx);
    f->fn();
    f->done = true;
    context_ending(f->ctx);
    f->rt->suspend();
    std::unreachable();  // the scheduler never resumes a done fiber
}
