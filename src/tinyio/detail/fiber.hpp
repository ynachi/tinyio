#pragma once
#include <cassert>
#include <cstddef>
#include <cstdint>

#include "tinyio/detail/context.hpp"
#include "tinyio/detail/sanitizer_hooks.hpp"

namespace tinyio {
class IO;

using FiberId = std::uint64_t;
}  // namespace tinyio

namespace tinyio::detail::fiber {
/// \brief Represents the execution lifecycle of a cooperative fiber.
enum class FiberState : std::uint8_t {
    /// The fiber is in the ready queue, waiting for the scheduler to give it CPU time.
    ready,

    /// The fiber is currently actively executing on the OS thread.
    running,

    /// The fiber is suspended, waiting for an io_uring completion event from the kernel.
    waiting,

    /// The fiber's task function has returned and it is queued for cleanup/destruction.
    done,
};

/// \brief Indicates why a fiber is suspended.
///
/// A fiber that parks on a synchronization primitive records WHICH primitive
/// it is waiting for, so a runtime that quiesces with parked fibers can name
/// the culprit instead of printing a count. There is no counter to maintain:
/// the reason lives in the fiber that is parked, which is the one place that
/// cannot lose it.
enum class WaitKind : std::uint8_t {
    none,
    /// Parked on an io_uring completion.
    io,
    /// Parked on a Mutex.
    mutex,
    /// Parked on a Semaphore.
    semaphore,
    /// Parked on a Latch.
    latch,
    /// Parked on a one-shot Baton.
    baton,
    /// Parked on a TaskGroup.
    task_group,
    /// Parked waiting for a fixed buffer slot.
    buffer_pool,
};

/// @brief The human-readable name of a wait reason, for diagnostics.
[[nodiscard]] constexpr const char* WaitKindName(const WaitKind kind) noexcept {
    switch (kind) {
        case WaitKind::none:
            return "none";
        case WaitKind::io:
            return "I/O";
        case WaitKind::mutex:
            return "Mutex";
        case WaitKind::semaphore:
            return "Semaphore";
        case WaitKind::latch:
            return "Latch";
        case WaitKind::baton:
            return "Baton";
        case WaitKind::task_group:
            return "TaskGroup";
        case WaitKind::buffer_pool:
            return "FixedBufferPool";
    }
    return "unknown";
}

struct Fiber;

/// \brief State for a single asynchronous I/O operation.
///
/// The owning Fiber* is passed directly to `io_uring_sqe_set_data64()`. When the
/// kernel finishes the operation, the scheduler recovers the Fiber* directly
/// from the CQE without an extra pointer hop.
struct Operation {
    /// Absolute CLOCK_MONOTONIC deadline (ns) while this op is armed in the
    /// runtime's TimerWheel; 0 when no timeout is attached.
    uint64_t deadline_ns = 0;

    /// The kernel's result, copied from the CQE: a negative errno on failure,
    /// otherwise the operation's result (bytes transferred, a new fd, or 0).
    /// IO::Syscall() turns it into a Result once the fiber resumes.
    int cqe_res = 0;

    /// Set by the timer wheel when it expires this op (before issuing the
    /// ASYNC_CANCEL). Lets Syscall() map the resulting -ECANCELED to
    /// ETIMEDOUT instead of ECANCELED.
    bool timed_out = false;
};

/// \brief Represents a single cooperative thread of execution (fiber).
///
/// Fields are ordered so the hot CQE-drain and context-switch path
/// (context, runtime, state, wait_kind, timer_armed, timer_level, timer_slot,
/// operation, id, all_fibers_index, task_ptr) fits inside a single 64-byte
/// cache line in release builds.
struct alignas(64) Fiber {
    /// Holds the CPU register state (Stack Pointer) when the fiber is suspended.
    context::Context context{};

    /// Pointer to the main event loop / scheduler that owns this fiber.
    IO* runtime = nullptr;

    /// The current lifecycle status of the fiber. `ready` means exactly "in the
    /// runtime's ready queue": PushReady() relies on it to queue a fiber once.
    FiberState state = FiberState::ready;

    /// Why the fiber is suspended.
    WaitKind wait_kind = WaitKind::none;

    /// True while the fiber is armed in the TimerWheel.
    bool timer_armed = false;

    /// TimerWheel level [0..3], or 4 for the overflow list while timer_armed.
    std::uint8_t timer_level = 0;

    /// TimerWheel slot index [0..63] within timer_level while timer_armed.
    std::uint8_t timer_slot = 0;

    /// The pre-allocated I/O operation data. By embedding this inside the fiber,
    /// we avoid heap allocations for every single read/write operation.
    ///
    /// Invariant: only one operation may be in flight per fiber at a time.
    /// This is enforced structurally — the fiber is suspended (state == waiting)
    /// for the entire duration of an operation, so it cannot submit a second one
    /// until the first CQE is received and the fiber is resumed. The assertion
    /// `state == FiberState::running` in IO::Syscall() makes this explicit.
    Operation operation{};

    /// A unique, monotonically increasing identifier for debugging.
    FiberId id = 0;

    /// Position in the runtime's all_fibers_ vector (O(1) removal).
    std::size_t all_fibers_index = 0;

    /// Pointer to the callable constructed at the top of this fiber's stack.
    void* task_ptr = nullptr;

    /// Intrusive doubly-linked list links owned by TimerWheel while timer_armed.
    Fiber* timer_prev = nullptr;
    Fiber* timer_next = nullptr;

    /// Type-erased destructor for the stack-allocated callable; cleared once run.
    void (*destroy_task)(void*) noexcept = nullptr;

    /// The allocated memory region for the fiber's local execution stack.
    stack::Stack stack{};

    /// Owning slab arena for this fiber slot (where Fiber itself is embedded).
    stack::StackArena* arena = nullptr;

    /// Integration state for Address Sanitizer (ASAN) and Thread Sanitizer (TSAN).
    [[no_unique_address]] ToolFiberState tools{};

    void DestroyTask() noexcept {
        if (destroy_task != nullptr) {
            const auto fn = destroy_task;
            void* ptr = task_ptr;
            destroy_task = nullptr;
            task_ptr = nullptr;
            fn(ptr);
        }
    }
};

static_assert(sizeof(Operation) == 16);
static_assert(offsetof(Fiber, timer_slot) + sizeof(Fiber::timer_slot) <= 64);
static_assert(offsetof(Fiber, operation) + sizeof(Operation) <= 64);
static_assert(offsetof(Fiber, timer_prev) >= 64);

/// \brief Zero-allocation intrusive FIFO queue of stack-allocated wait nodes.
///
/// Requires `Node::next` (`Node*`). A node lives on the waiting fiber's stack
/// while parked and must be popped from the queue before Unpark().
template <typename Node>
class IntrusiveQueue {
public:
    constexpr IntrusiveQueue() noexcept = default;

    IntrusiveQueue(const IntrusiveQueue&) = delete;
    IntrusiveQueue& operator=(const IntrusiveQueue&) = delete;
    IntrusiveQueue(IntrusiveQueue&&) = delete;
    IntrusiveQueue& operator=(IntrusiveQueue&&) = delete;

    [[nodiscard]] bool Empty() const noexcept { return head_ == nullptr; }
    [[nodiscard]] std::size_t Size() const noexcept { return size_; }

    void PushBack(Node* node) noexcept {
        assert(node != nullptr && node->next == nullptr);
        if (tail_ != nullptr) {
            tail_->next = node;
        } else {
            head_ = node;
        }
        tail_ = node;
        ++size_;
    }

    /// The oldest waiter, or nullptr when there is none.
    [[nodiscard]] Node* PopFront() noexcept {
        Node* node = head_;
        if (node == nullptr) {
            return nullptr;
        }
        head_ = node->next;
        if (head_ == nullptr) {
            tail_ = nullptr;
        }
        node->next = nullptr;
        --size_;
        return node;
    }

    void Clear() noexcept {
        while (PopFront() != nullptr) {
        }
    }

private:
    Node* head_ = nullptr;
    Node* tail_ = nullptr;
    std::size_t size_ = 0;
};

struct WaitNode {
    Fiber* fiber = nullptr;
    WaitNode* next = nullptr;
};

using FiberWaitQueue = IntrusiveQueue<WaitNode>;
}  // namespace tinyio::detail::fiber
