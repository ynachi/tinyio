#include "tinyio-next/runtime.hpp"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <stop_token>

#include "tinyio/check.hpp"

#include "tinyio-next/context.hpp"
#include "tinyio-next/fiber.hpp"
#include "tinyio-next/todo.hpp"

namespace tinyio::next {

// Step 5

Runtime::Runtime(RuntimeConfig config)
    : stacks_(config.max_fibers, config.stack_size), fibers_(config.max_fibers) {
    for (std::size_t i = 0; i < config.max_fibers; ++i) {
        fibers_[i].stack = stacks_[i];
        fibers_[i].rt = this;
        pool_.PushBack(&fibers_[i]);
    }
}

// What should happen if a fiber is still suspended here?
// TODO: ynachi - come back to this
Runtime::~Runtime() = default;

bool Runtime::Spawn(std::move_only_function<void()> fn) noexcept {
    TINYIO_CHECK(static_cast<bool>(fn)) << "Cannot spawn an empty function";
    // Get a fiber from the pool, remember stack_[i] is linked to fibers_[i]
    // So no need to separately try to get a stack frame
    Fiber* f = pool_.PopFront();
    assert(!f->done && "We should not be able to pop a running fiber");
    if (f == nullptr) {
        // the is no more space left in the pool
        return false;
    }

    f->fn = std::move(fn);
    f->ctx = ForgeStack(f->stack, FiberMain, f);

    ++live_fibers_;
    ready_.PushBack(f);
    return true;
}

void Runtime::Run(std::stop_token st) {
    // IO uring, and stop things. TODO later. for now, use wile true
    while (true) {
        // do io uring things
        ResumeReadyFibers(k_max_resume_per_tick);
    }
}

void Runtime::ResumeReadyFibers(std::size_t max) noexcept {
    std::size_t to_resume = std::max(max, ready_.Size());
    for (size_t i = 0; i < to_resume; ++i) {
        Resume(ready_.PopFront());
    }
}

void Runtime::Yield() { todo("Runtime::yield"); }

void Runtime::Resume(Fiber* f) noexcept {
    assert(current_ == nullptr && "Resume must only be called from the scheduler");
    assert(f != nullptr && f->rt == this);
    assert(!f->done && "Cannot resume a completed fiber");
    assert(f->next == nullptr && "Cannot resume a fiber still linked in a list");

    current_ = f;
    SwitchContext(scheduler_, f->ctx);
    current_ = nullptr;

    if (f->done) {
        Recycle(f);
    }
}

void Runtime::Suspend() noexcept {
    assert(current_ != nullptr && "Suspend must only be called from a running fiber");
    SwitchContext(current_->ctx, scheduler_);
}

void Runtime::Recycle(Fiber* f) noexcept {
    assert(current_ == nullptr && "Recycle must only be called from the scheduler");
    assert(!f->fn && "FiberMain must release the captures");
    assert(f != nullptr && f->rt == this);
    assert(f->done && "Cannot recycle a fiber before it finishes");
    assert(f->next == nullptr && "Cannot recycle a fiber still linked in a list");
    assert(live_fibers_ > 0);

    f->done = false;
    --live_fibers_;
    // LIFO: keeps the warmest stack pages hot in cache/RAM
    pool_.PushFront(f);

    assert(pool_.Size() + live_fibers_ == fibers_.size());
}

// Step 7

Result<unsigned> Runtime::read(int, void*, unsigned, off_t) { todo("Runtime::read"); }
Result<unsigned> Runtime::write(int, const void*, unsigned, off_t) { todo("Runtime::write"); }
Result<void> Runtime::fdatasync(int) { todo("Runtime::fdatasync"); }

}  // namespace tinyio::next
