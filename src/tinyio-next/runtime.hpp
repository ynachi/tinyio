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

#include "fiber.hpp"
#include "fiber_list.hpp"
#include "stack_arena.hpp"

#include <sys/types.h>

#include <cstddef>
#include <expected>
#include <functional>
#include <system_error>
#include <vector>

namespace tinyio::next {

template <class T>
using Result = std::expected<T, std::errc>;

struct RuntimeConfig {
    std::size_t max_fibers = 10'000;
    std::size_t stack_size = 64 * 1024;
    // Step 6: SQ and CQ sizes.
};

class Runtime {
public:
    explicit Runtime(RuntimeConfig config = {});
    ~Runtime();

    Runtime(const Runtime&) = delete;
    Runtime& operator=(const Runtime&) = delete;

    // --- Step 5: scheduling ---

    // Queues fn to run on a new fiber. false: every stack is in use, and fn
    // has been destroyed. Callable from a fiber, or before run().
    [[nodiscard]] bool spawn(std::move_only_function<void()> fn);

    // Runs until no fiber is alive.
    void run();

    // Fiber only. Lets the other ready fibers run first.
    void yield();

    // --- Step 7: I/O, fiber only. A short read or write is a success. ---

    [[nodiscard]] Result<unsigned> read(int fd, void* buf, unsigned len, off_t offset);
    [[nodiscard]] Result<unsigned> write(int fd, const void* buf, unsigned len, off_t offset);
    [[nodiscard]] Result<void>     fdatasync(int fd);

private:
    friend void fiber_main(void*) noexcept;  // calls suspend() one last time

    void resume(Fiber* f);   // scheduler -> fiber
    void suspend();          // fiber -> scheduler
    void recycle(Fiber* f);  // done fiber -> pool

    StackArena         stacks_;
    std::vector<Fiber> fibers_;  // fibers_[i] owns stack i; never resized
    FiberList          pool_;
    FiberList          ready_;
    Fiber*             current_     = nullptr;
    Context            scheduler_;
    std::size_t        live_fibers_ = 0;

    // Step 6: the ring, and reserve_sqes(n).
};

}  // namespace tinyio::next
