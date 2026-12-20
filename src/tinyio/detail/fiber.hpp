#pragma once
#include <cassert>
#include <cstddef>
#include <cstdint>

#include "tinyio/detail/context.hpp"
#include "tinyio/detail/sanitizer_hooks.hpp"
#include "tinyio/detail/stack.hpp"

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
};

inline constexpr std::size_t k_wait_kind_count = static_cast<std::size_t>(WaitKind::baton) + 1;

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
    }
    return "unknown";
}

struct Fiber;

/// \brief Represents a single cooperative thread of execution (fiber).
///
/// Fields are ordered so the hot CQE-drain and context-switch path
/// (context, runtime, state, wait_kind, pending_ops, id, all_fibers_index,
/// task_ptr, destroy_task) fits inside a single 64-byte cache line in
/// release builds.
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

    /// Number of in-flight I/O ops this fiber is waiting on before waking.
    std::uint32_t pending_ops = 0;

    /// A unique, monotonically increasing identifier for debugging.
    FiberId id = 0;

    /// Position in the runtime's all_fibers_ vector (O(1) removal).
    std::size_t all_fibers_index = 0;

    /// Pointer to the callable constructed at the top of this fiber's stack.
    void* task_ptr = nullptr;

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

static_assert(offsetof(Fiber, destroy_task) + sizeof(Fiber::destroy_task) <= 64);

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
