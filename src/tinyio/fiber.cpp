#include "tinyio/fiber.hpp"

#include <utility>

#include "tinyio/runtime.hpp"

namespace tinyio {

void FiberMain(void* arg) noexcept {
    auto* f = static_cast<Fiber*>(arg);
    ContextStarted(f->ctx);
    f->fn();
    f->fn = nullptr;
    f->done = true;
    ContextEnding(f->ctx);
    f->rt->Suspend();
    std::unreachable();  // the scheduler never resumes a done fiber
}

}  // namespace tinyio
