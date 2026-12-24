#include "tinyio-next/fiber.hpp"

#include <utility>

#include "tinyio-next/runtime.hpp"

namespace tinyio::next {

void fiber_main(void* arg) noexcept {
    auto* f = static_cast<Fiber*>(arg);
    ContextStarted(f->ctx);
    f->fn();
    f->done = true;
    ContextEnding(f->ctx);
    f->rt->Suspend();
    std::unreachable();  // the scheduler never resumes a done fiber
}

}  // namespace tinyio::next
