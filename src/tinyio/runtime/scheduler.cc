#include <cassert>
#include <cerrno>
#include <exception>
#include <memory>
#include <new>
#include <utility>

#include "tinyio/runtime/runtime.hpp"

namespace tinyio {
//
// Fiber management
//
void IO::PushReady(detail::fiber::Fiber* fiber) noexcept {
    assert(fiber != nullptr && fiber->state != detail::fiber::FiberState::done);
    // Ready means "in the ready queue": a fiber is queued at most once, however
    // many wakeups it got.
    if (fiber->state == detail::fiber::FiberState::ready) {
        return;
    }
    fiber->state = detail::fiber::FiberState::ready;
    ready_queue_.Push(fiber);
}

detail::fiber::Fiber* IO::PopReady() noexcept {
    detail::fiber::Fiber* fiber = nullptr;
    (void)ready_queue_.Pop(fiber);
    return fiber;
}

void IO::RemoveFromAllFibers(detail::fiber::Fiber* fiber) noexcept {
    // Swap-and-pop: move the last fiber into the hole.
    detail::fiber::Fiber* last = all_fibers_.back();
    all_fibers_[fiber->all_fibers_index] = last;
    last->all_fibers_index = fiber->all_fibers_index;
    all_fibers_.pop_back();
}

void IO::DestroyFiber(detail::fiber::Fiber* fiber) noexcept {
    // A fiber finishes while it runs: it is out of the ready queue, and its
    // last operation completed, which took it out of the timer wheel.
    assert(fiber->state == detail::fiber::FiberState::done && !fiber->timer_armed &&
           fiber->pending_ops == 0);
    fiber->DestroyTask();

    detail::ToolsDestroyFiber(fiber->tools);
    ReleaseOrRecycleFiber(fiber);
    --live_fibers_;
}

void IO::DestroyAllFibers() noexcept {
    // all_fibers_ owns every fiber, idle ones included, so the other
    // containers only need to forget their pointers.
    for (detail::fiber::Fiber* fiber : all_fibers_) {
        fiber->DestroyTask();
        detail::ToolsDestroyFiber(fiber->tools);
        auto* arena = fiber->arena;
        auto stack = fiber->stack;
        fiber->~Fiber();
        arena->Deallocate(stack);
    }
    all_fibers_.clear();
    idle_fibers_.clear();
    ready_queue_.Clear();
}

detail::stack::StackArena* IO::FindOrCreateStackArena(const std::size_t stack_size) noexcept {
    const std::size_t normalized = default_stack_arena_->NormalizeUsableAlloc(stack_size);
    if (normalized == default_stack_arena_->UsableAllocSize()) {
        return default_stack_arena_.get();
    }

    for (const auto& arena : extra_stack_arenas_) {
        if (arena->UsableAllocSize() == normalized) {
            return arena.get();
        }
    }
    std::unique_ptr<detail::stack::StackArena> created(new (std::nothrow) detail::stack::StackArena(
        stack_size, opts_.guard_size, sizeof(detail::fiber::Fiber)));
    if (!created) {
        return nullptr;
    }

    try {
        extra_stack_arenas_.push_back(std::move(created));
    } catch (...) {
        return nullptr;
    }

    return extra_stack_arenas_.back().get();
}

Result<detail::fiber::Fiber*> IO::AllocateFiber(const std::size_t stack_size) noexcept {
    if (!IsOwnerThread()) {
        return Error::FailErrno(EPERM, "spawn");
    }

    detail::stack::StackArena* arena = default_stack_arena_.get();
    if (stack_size != 0 && stack_size != opts_.stack_size) {
        // A runtime-supplied size must not reach the arena unchecked: its
        // size arithmetic would overflow and the constructor would abort.
        if (!detail::stack::StackArena::SizesValid(stack_size, opts_.guard_size,
                                                   sizeof(detail::fiber::Fiber))) {
            return Error::FailErrno(EINVAL, "spawn");
        }
        arena = FindOrCreateStackArena(stack_size);
        if (arena == nullptr) {
            return Error::FailErrno(ENOMEM, "spawn");
        }
    }

    if (arena == default_stack_arena_.get() && !idle_fibers_.empty()) {
        detail::fiber::Fiber* fiber = idle_fibers_.back();
        idle_fibers_.pop_back();
        return fiber;
    }

    TRY(stack, arena->Allocate());

    // Fiber lives right above stack.high (inside the same slot, outside the
    // ASan-tracked [stack.low, stack.high) stack region).
    TINYIO_CHECK(reinterpret_cast<std::uintptr_t>(stack.high) % alignof(detail::fiber::Fiber) == 0)
        << "Fiber slot misaligned";
    auto* fiber = ::new (stack.high) detail::fiber::Fiber();
    fiber->runtime = this;
    fiber->stack = stack;
    fiber->arena = arena;
    fiber->all_fibers_index = all_fibers_.size();
    try {
        all_fibers_.push_back(fiber);
    } catch (...) {
        fiber->~Fiber();
        arena->Deallocate(stack);
        return Error::FailErrno(ENOMEM, "spawn");
    }
    return fiber;
}

void IO::ReleaseOrRecycleFiber(detail::fiber::Fiber* fiber) noexcept {
    if (fiber->arena == default_stack_arena_.get() && idle_fibers_.size() < opts_.max_idle_fibers) {
        // Keep it, stack included, for the next spawn. It stays in all_fibers_.
        idle_fibers_.push_back(fiber);
    } else {
        // Over the cache limit or custom stack size: destroy Fiber and return
        // its slot to the owning StackArena.
        RemoveFromAllFibers(fiber);
        auto* arena = fiber->arena;
        auto stack = fiber->stack;
        fiber->~Fiber();
        arena->Deallocate(stack);
    }
}

FiberId IO::EnqueueFiber(detail::fiber::Fiber* fiber, void* stack_top,
                         const detail::context::EntryFn entry) noexcept {
    ++live_fibers_;

    // Every execution gets a fresh id, a recycled fiber included.
    fiber->id = next_fiber_id_++;
    detail::ToolsCreateFiber(fiber->tools, fiber->stack);
    detail::context::Make(fiber->context, stack_top, entry, fiber);

    // A new or recycled fiber is in no queue yet.
    fiber->state = detail::fiber::FiberState::ready;
    ready_queue_.Push(fiber);

    return fiber->id;
}

TIO_NOINLINE TIO_NO_SANITIZE_ADDRESS void IO::ResumeFiber(detail::fiber::Fiber* fiber) noexcept {
    current_fiber_ = fiber;
    fiber->state = detail::fiber::FiberState::running;

    detail::ToolsBeforeSwitch(scheduler_tools_, &fiber->tools, &fiber->stack);
    detail::context::Switch(scheduler_context_, fiber->context);
    detail::ToolsAfterSwitch(scheduler_tools_);

    // Back on the scheduler.
    current_fiber_ = nullptr;
}

TIO_NOINLINE TIO_NO_SANITIZE_ADDRESS void IO::SuspendFiber(detail::fiber::Fiber* fiber) noexcept {
    detail::ToolsBeforeSwitch(fiber->tools, &scheduler_tools_, nullptr);
    detail::context::Switch(fiber->context, scheduler_context_);
    detail::ToolsAfterSwitch(fiber->tools, &scheduler_tools_);
}

[[nodiscard]] Result<void> IO::Yield() noexcept {
    CheckCanSubmit("yield");

    if (stopping_.load(std::memory_order_relaxed)) {
        return Error::FailErrno(ECANCELED, "yield");
    }

    PushReady(current_fiber_);
    SuspendFiber(current_fiber_);

    return {};
}

bool IO::HasLiveFibers() const noexcept { return live_fibers_ > 0; }

[[noreturn]] TIO_NOINLINE TIO_NO_SANITIZE_ADDRESS void IO::FinishCurrentFiber(
    detail::fiber::Fiber* fiber) noexcept {
    fiber->state = detail::fiber::FiberState::done;

    detail::ToolsBeforeSwitch(fiber->tools, &scheduler_tools_, nullptr, true);
    // Last switch out. The stack pointer saved into fiber->context is never
    // resumed: a recycled fiber gets a fresh frame from context::Make().
    detail::context::Switch(fiber->context, scheduler_context_);

    std::terminate();
}

// First code a new fiber runs, on its own stack, reached through the
// trampoline in context.cc. ResumeFiber() saved the scheduler's context in
// the switch that got us here, so there is nothing to record.
TIO_NOINLINE TIO_NO_SANITIZE_ADDRESS void IO::EnterFiber(detail::fiber::Fiber* fiber) noexcept {
    assert(fiber != nullptr && fiber->runtime != nullptr);

    // Complete the ASAN fiber switch ResumeFiber() started and capture the
    // scheduler's stack bounds on the very first switch out of it. A brand-new
    // fiber has no fake stack to restore: fiber->tools.asan_fake_stack is still
    // the nullptr ToolsCreateFiber() set.
    detail::ToolsAfterSwitch(fiber->tools, &fiber->runtime->scheduler_tools_);
}

}  // namespace tinyio
