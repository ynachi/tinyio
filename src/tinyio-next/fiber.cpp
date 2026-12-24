#include "fiber.hpp"

#include "runtime.hpp"

#include <utility>

namespace tinyio::next {

void fiber_main(void* arg) noexcept {
    auto* f = static_cast<Fiber*>(arg);
    ContextStarted(f->ctx);
    f->fn();
    f->done = true;
    ContextEnding(f->ctx);
    f->rt->suspend();
    std::unreachable();  // the scheduler never resumes a done fiber
}

}  // namespace tinyio::next
