#pragma once
// Steps 5 to 7. YOURS. One Runtime per thread; nothing here is thread-safe.
//
// Rules:
//   1. Only resume() writes current_.
//   2. A fiber never leaves an I/O call before its CQE arrives.
//   3. Only the scheduler recycles a stack, after `done`.
//   4. A fiber is in at most one list at a time.
//   5. A Runtime never moves: fibers point to it.
//   6. Reserve every SQE before preparing the first one.

#include <sys/types.h>

#include <cstddef>
#include <functional>
#include <stop_token>
#include <vector>

#include "tinyio-next/fiber.hpp"
#include "tinyio-next/fiber_list.hpp"
#include "tinyio-next/result.hpp"
#include "tinyio-next/stack_arena.hpp"
#include "tinyio-next/uring.hpp"

namespace tinyio::next {

struct RuntimeConfig {
    std::size_t max_fibers = 10'000;
    std::size_t stack_size = 64 * 1024;
    RingConfig ring_cfg{};
};

class Runtime {
public:
    explicit Runtime(RuntimeConfig config = {});
    ~Runtime();

    Runtime(const Runtime&) = delete;
    Runtime& operator=(const Runtime&) = delete;
    Runtime(Runtime&&) = delete;
    Runtime& operator=(Runtime&&) = delete;

    // --- Step 5: scheduling ---

    // Schedule this function. It will actually run inside the Run() method
    [[nodiscard]] bool Spawn(std::move_only_function<void()> fn) noexcept;

    // Runs until no fiber is alive.
    void Run(std::stop_token st);

    // Fiber only. Lets the other ready fibers run first.
    void Yield() noexcept;

    // --- Step 7: I/O, fiber only. A short read or write is a success. ---

    [[nodiscard]] Result<unsigned> Read(int fd, void* buf, unsigned len, off_t offset);
    [[nodiscard]] Result<unsigned> Write(int fd, const void* buf, unsigned len, off_t offset);
    [[nodiscard]] Result<void> Fdatasync(int fd);

private:
    friend void FiberMain(void*) noexcept;  // calls suspend() one last time

    static constexpr std::size_t k_max_resume_per_tick = 256;

    void ResumeReadyFibers(std::size_t max) noexcept;

    void Resume(Fiber* f) noexcept;   // scheduler -> fiber
    void Suspend() noexcept;          // fiber -> scheduler
    void Recycle(Fiber* f) noexcept;  // done fiber -> pool

    StackArena stacks_;
    std::vector<Fiber> fibers_;  // fibers_[i] owns stack i; never resized
    // Fiber Pool: PushFront + PopFront (LIFO). Use the warm stacks first
    FiberList pool_;
    FiberList ready_;
    Fiber* current_ = nullptr;
    Context scheduler_;
    std::size_t live_fibers_ = 0;
    detail::Uring ring_;

    // Step 6: the ring, and reserve_sqes(n).
};

}  // namespace tinyio::next
