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
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <stop_token>
#include <vector>

#include "tinyio/fd.hpp"
#include "tinyio/fiber.hpp"
#include "tinyio/fiber_list.hpp"
#include "tinyio/fixed_buffer.hpp"
#include "tinyio/net.hpp"
#include "tinyio/result.hpp"
#include "tinyio/stack_arena.hpp"
#include "tinyio/uring.hpp"

namespace tinyio {

struct RuntimeConfig {
    std::size_t max_fibers = 10'000;
    std::size_t stack_size = 64 * 1024;
    RingConfig ring_cfg{};
    BufferPoolConfig buffer_pools{};
};

class Runtime {
public:
    explicit Runtime(UringID id, RuntimeConfig config = {});
    ~Runtime();

    Runtime(const Runtime&) = delete;
    Runtime& operator=(const Runtime&) = delete;
    Runtime(Runtime&&) = delete;
    Runtime& operator=(Runtime&&) = delete;

    // Schedule this function. It will actually run inside the Run() method
    [[nodiscard]] bool Spawn(std::move_only_function<void()> fn) noexcept;

    // Runs until no fiber is alive and st can no longer request a stop (empty token,
    // stop requested, or all stop_sources destroyed). When stop is requested, cancels
    // all in-flight I/O operations with ECANCELED and drains live fibers before exiting.
    // If Run() is already parked idle with no live fibers, the caller must call
    // request_stop() before destroying the last stop_source (~stop_source() does not
    // invoke std::stop_callback).
    void Run(std::stop_token st);

    // Fiber only. Lets the other ready fibers run first.
    void Yield() noexcept;

    // Fiber only. All I/O takes UniqueFd; Read/Write transfer `len` bytes at file
    // `offset` into/from `buf` starting at `buf_off` (`buf_off + len <= buf.Size()`).
    // If `deadline` is set, links a CLOCK_MONOTONIC timeout and fails with
    // `std::errc::timed_out` when it expires first.
    [[nodiscard]] Result<UniqueFd> Open(
        const char* path, int flags, mode_t mode = 0,
        std::optional<std::chrono::steady_clock::time_point> deadline = std::nullopt) noexcept;

    [[nodiscard]] Result<UniqueFd> Accept(
        const UniqueFd& listener, SocketAddress* peer = nullptr,
        std::optional<std::chrono::steady_clock::time_point> deadline = std::nullopt) noexcept;

    [[nodiscard]] Result<UniqueFd> Connect(
        const SocketAddress& addr,
        std::optional<std::chrono::steady_clock::time_point> deadline = std::nullopt) noexcept;

    [[nodiscard]] Result<void> Close(UniqueFd fd) noexcept;

    [[nodiscard]] Result<unsigned> Read(
        const UniqueFd& fd, FixedBuffer& buf, unsigned len, std::uint64_t offset,
        unsigned buf_off = 0,
        std::optional<std::chrono::steady_clock::time_point> deadline = std::nullopt) noexcept;

    [[nodiscard]] Result<unsigned> Write(
        const UniqueFd& fd, const FixedBuffer& buf, unsigned len, std::uint64_t offset,
        unsigned buf_off = 0,
        std::optional<std::chrono::steady_clock::time_point> deadline = std::nullopt) noexcept;

    [[nodiscard]] Result<void> Fsync(
        const UniqueFd& fd, bool datasync = false,
        std::optional<std::chrono::steady_clock::time_point> deadline = std::nullopt) noexcept;

    [[nodiscard]] Result<void> Ftruncate(
        const UniqueFd& fd, std::uint64_t length,
        std::optional<std::chrono::steady_clock::time_point> deadline = std::nullopt) noexcept;

    // Socket I/O using caller-owned spans (not registered fixed buffers).
    // Send always adds MSG_NOSIGNAL.
    [[nodiscard]] Result<std::size_t> Send(
        const UniqueFd& fd, std::span<const std::byte> buf, int flags = 0,
        std::optional<std::chrono::steady_clock::time_point> deadline = std::nullopt) noexcept;

    [[nodiscard]] Result<std::size_t> Recv(
        const UniqueFd& fd, std::span<std::byte> buf, int flags = 0,
        std::optional<std::chrono::steady_clock::time_point> deadline = std::nullopt) noexcept;

    // Removes a file or empty directory (POSIX remove(3) semantics).
    [[nodiscard]] Result<void> Remove(
        const char* path,
        std::optional<std::chrono::steady_clock::time_point> deadline = std::nullopt) noexcept;

    [[nodiscard]] Result<void> Rename(
        const char* old_path, const char* new_path, unsigned flags = 0,
        std::optional<std::chrono::steady_clock::time_point> deadline = std::nullopt) noexcept;

    [[nodiscard]] Result<void> Sleep(std::chrono::nanoseconds duration) noexcept;

    // Non-blocking O(1) LIFO pop from `cls`; returns std::nullopt when that class
    // is empty or unconfigured. Not thread-safe: call on the loop thread (or before Run()).
    [[nodiscard]] std::optional<FixedBuffer> GetBuffer(SizeClass cls) noexcept;

private:
    friend void FiberMain(void*) noexcept;
    friend class FixedBuffer;

    struct BufferSlots {
        std::size_t arena_offset = 0;
        std::uint32_t capacity = 0;
        std::uint32_t free_top = 0;
        std::vector<std::uint32_t> free;  // fixed-size LIFO stack indexed by free_top
    };

    static constexpr std::size_t k_max_resume_per_tick = 256;

    void ResumeReadyFibers(std::size_t max) noexcept;

    void Resume(Fiber* f) noexcept;   // scheduler -> fiber
    void Suspend() noexcept;          // fiber -> scheduler
    void Recycle(Fiber* f) noexcept;  // done fiber -> pool
    std::size_t ReapCqes() noexcept;
    [[nodiscard]] Result<void> EnsureSqSpace(unsigned n) noexcept;
    bool ArmWake() noexcept;
    bool CancelAllInFlight() noexcept;
    void ReleaseBuffer(SizeClass cls, std::uint32_t slot) noexcept;
    void CheckFixed(const FixedBuffer& buf, unsigned len, unsigned buf_off) const noexcept;

    template <std::size_t N>
    [[nodiscard]] Result<std::array<io_uring_sqe*, N>> ReserveSqes() noexcept;

    template <class Prepare>
    [[nodiscard]] Result<unsigned> DoIo(
        Prepare prepare,
        std::optional<std::chrono::steady_clock::time_point> deadline = std::nullopt) noexcept;

    StackArena stacks_;
    std::vector<Fiber> fibers_;  // fibers_[i] owns stack i; never resized
    // Fiber Pool: PushFront + PopFront (LIFO). Use the warm stacks first
    FiberList pool_;
    FiberList ready_;
    Fiber* current_ = nullptr;
    Context scheduler_;
    std::size_t live_fibers_ = 0;
    std::size_t in_flight_io_ = 0;
    bool stopping_ = false;
    bool cancel_in_flight_ = false;
    BufferArena buffers_;
    std::array<BufferSlots, k_num_classes> buffer_slots_{};
    detail::Uring ring_;
};

}  // namespace tinyio
