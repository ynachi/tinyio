#pragma once
//
// Rules:
//   1. Only resume() writes current_.
//   2. A fiber never leaves an I/O call before its CQE arrives.
//   3. Only the scheduler recycles a stack, after `done`.
//   4. A fiber is in at most one list at a time.
//   5. A Runtime never moves: fibers point to it.
//   6. Reserve every SQE before preparing the first one.

#include <sys/types.h>

#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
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
    explicit Runtime(UringID id, RuntimeConfig config = {});
    ~Runtime();

    Runtime(const Runtime&) = delete;
    Runtime& operator=(const Runtime&) = delete;
    Runtime(Runtime&&) = delete;
    Runtime& operator=(Runtime&&) = delete;

    // --- Step 5: scheduling ---

    // Schedule this function. It will actually run inside the Run() method
    [[nodiscard]] bool Spawn(std::move_only_function<void()> fn) noexcept;

    // Runs until no fiber is alive and, if st can be stopped, a stop was requested.
    void Run(std::stop_token st);

    // Fiber only. Lets the other ready fibers run first.
    void Yield() noexcept;

    Result<unsigned> Read(int fd, void* buf, unsigned len, uint64_t offset) {
        return DoIo([&](io_uring_sqe* sqe) { io_uring_prep_read(sqe, fd, buf, len, offset); });
    }

    Result<unsigned> Write(int fd, const void* buf, unsigned len, uint64_t offset) {
        return DoIo([&](io_uring_sqe* sqe) { io_uring_prep_write(sqe, fd, buf, len, offset); });
    }

    Result<void> Fdatasync(int fd) {
        auto r = DoIo([&](io_uring_sqe* sqe) { io_uring_prep_fsync(sqe, fd, IORING_FSYNC_DATASYNC); });
        if (!r) {
            return Err(r.error());
        }
        return {};
    }

private:
    friend void FiberMain(void*) noexcept;  // calls suspend() one last time

    static constexpr std::size_t k_max_resume_per_tick = 256;

    void ResumeReadyFibers(std::size_t max) noexcept;

    void Resume(Fiber* f) noexcept;   // scheduler -> fiber
    void Suspend() noexcept;          // fiber -> scheduler
    void Recycle(Fiber* f) noexcept;  // done fiber -> pool
    std::size_t ReapCqes() noexcept;
    Result<void> EnsureSqSpace(unsigned n) noexcept;
    bool ArmWake() noexcept;

    template <std::size_t N>
    Result<std::array<io_uring_sqe*, N>> ReserveSqes() noexcept {
        static_assert(N > 0);
        if (auto ok = EnsureSqSpace(N); !ok) [[unlikely]] {
            return std::unexpected(ok.error());
        }
        std::array<io_uring_sqe*, N> sqes{};
        for (std::size_t i = 0; i < N; ++i) {
            sqes[i] = io_uring_get_sqe(&ring_.raw);
            assert(sqes[i] != nullptr);
        }
        return sqes;
    }

    template <class Prepare>
    Result<unsigned> DoIo(Prepare prepare) noexcept {
        assert(current_ != nullptr && "I/O must only be called from a running fiber");
        auto sqes = ReserveSqes<1>();
        if (!sqes) {
            return Err(sqes.error());
        }

         // lives on this fiber's stack until the CQE arrives
        IoWaiter waiter{.fiber = current_};
        io_uring_sqe* sqe = (*sqes)[0];
        prepare(sqe);
        io_uring_sqe_set_data(sqe, &waiter);

        ++in_flight_io_;
        ++current_->pending_cqes;
        Suspend();

        if (waiter.res < 0) {
            return Errno(-waiter.res);
        }
        return static_cast<unsigned>(waiter.res);
    }

    StackArena stacks_;
    std::vector<Fiber> fibers_;  // fibers_[i] owns stack i; never resized
    // Fiber Pool: PushFront + PopFront (LIFO). Use the warm stacks first
    FiberList pool_;
    FiberList ready_;
    Fiber* current_ = nullptr;
    Context scheduler_;
    std::size_t live_fibers_ = 0;
    std::size_t in_flight_io_ = 0;
    detail::Uring ring_;
};

}  // namespace tinyio::next
