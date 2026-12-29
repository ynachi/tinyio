#pragma once
//
// Rules:
//   1. Only Resume() and Yield() write current_.
//   2. A fiber never leaves an I/O call before its CQE arrives.
//   3. Only the scheduler recycles a stack, after `done`.
//   4. A fiber is in at most one list at a time.
//   5. A Runtime never moves: fibers point to it.
//   6. Reserve every SQE before preparing the first one.

#include <sys/types.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <type_traits>
#include <vector>

#include "tinyio/fd.hpp"
#include "tinyio/fiber.hpp"
#include "tinyio/fiber_list.hpp"
#include "tinyio/fixed_buffer.hpp"
#include "tinyio/net.hpp"
#include "tinyio/result.hpp"
#include "tinyio/stack_arena.hpp"

struct io_uring_sqe;

namespace tinyio {

namespace detail {
struct Uring;
}  // namespace detail

// Default timeout of every I/O call: wait as long as it takes.
inline constexpr std::chrono::nanoseconds k_no_timeout = std::chrono::nanoseconds::max();

struct RingConfig {
    std::uint32_t sq_entries = 1024;
    std::uint32_t cq_entries = 16384;
};

struct RuntimeConfig {
    std::size_t max_fibers = 10'000;
    std::size_t stack_size = 64 * 1024;
    RingConfig ring_cfg{};
    BufferPoolConfig buffer_pools{};
};

class Runtime {
public:
    explicit Runtime(RuntimeConfig config = {});
    ~Runtime();

    Runtime(const Runtime&) = delete;
    Runtime& operator=(const Runtime&) = delete;
    Runtime(Runtime&&) = delete;
    Runtime& operator=(Runtime&&) = delete;

    // Schedule this function. It will actually run inside the Run() method
    [[nodiscard]] bool Spawn(std::move_only_function<void()> fn) noexcept;

    // Runs until no fiber is alive and st can no longer request a stop (empty token,
    // If Run() is already parked idle with no live fibers, the caller must call
    // // stop requested, or all stop_sources destroyed).
    // request_stop() before destroying the last stop_source (~stop_source() does not
    // invoke std::stop_callback).
    void Run(std::stop_token st);

    // Fiber only. Lets the other ready fibers run first.
    void Yield() noexcept;

    // Fiber only. All I/O takes UniqueFd; Read/Write transfer `len` bytes at file
    // `offset` into/from `buf` starting at `buf_off` (`buf_off + len <= buf.Size()`).
    // `timeout` covers one call and fails it with `std::errc::timed_out`; zero or
    // less means "only if it can complete right away".
    [[nodiscard]] Result<UniqueFd> Open(const char* path, int flags, mode_t mode = 0,
                                        std::chrono::nanoseconds timeout = k_no_timeout) noexcept;

    [[nodiscard]] Result<UniqueFd> Accept(const UniqueFd& listener, SocketAddress* peer = nullptr,
                                          std::chrono::nanoseconds timeout = k_no_timeout) noexcept;

    [[nodiscard]] Result<UniqueFd> Connect(
        const SocketAddress& addr, std::chrono::nanoseconds timeout = k_no_timeout) noexcept;

    [[nodiscard]] Result<void> Close(UniqueFd fd) noexcept;

    // Fiber only. Cancels all currently in-flight operations on `fd` on this
    // runtime's ring (they complete with std::errc::operation_canceled). Returns
    // the number of canceled requests (0 if none were active or already completing).
    [[nodiscard]] Result<unsigned> Cancel(const UniqueFd& fd) noexcept;

    // Fiber only. Performs a single sweep canceling all currently in-flight
    // operations on this runtime's ring (they complete with
    // std::errc::operation_canceled). Returns the number of canceled requests
    // (0 if none were active or already completing); may include the internal
    // wakeup read if armed. Fibers already runnable may still submit new ops
    // after this returns unless they check stop_token first.
    [[nodiscard]] Result<unsigned> CancelAll() noexcept;

    // Fiber only. Suspends until the current Run()'s stop_token is requested
    // (or returns false immediately if Run() was given an empty stop_token).
    // If all stop_sources are destroyed without calling request_stop(), Run()
    // remains parked and this does not wake. Returns true if stop was requested.
    [[nodiscard]] bool WaitForStop() noexcept;

    [[nodiscard]] Result<unsigned> Read(const UniqueFd& fd, FixedBuffer& buf, unsigned len,
                                        std::uint64_t offset, unsigned buf_off = 0,
                                        std::chrono::nanoseconds timeout = k_no_timeout) noexcept;

    [[nodiscard]] Result<unsigned> Write(const UniqueFd& fd, const FixedBuffer& buf, unsigned len,
                                         std::uint64_t offset, unsigned buf_off = 0,
                                         std::chrono::nanoseconds timeout = k_no_timeout) noexcept;

    [[nodiscard]] Result<void> Fsync(const UniqueFd& fd, bool datasync = false,
                                     std::chrono::nanoseconds timeout = k_no_timeout) noexcept;

    [[nodiscard]] Result<void> Ftruncate(const UniqueFd& fd, std::uint64_t length,
                                         std::chrono::nanoseconds timeout = k_no_timeout) noexcept;

    // Socket I/O using caller-owned spans (not registered fixed buffers).
    // Send always adds MSG_NOSIGNAL.
    [[nodiscard]] Result<std::size_t> Send(
        const UniqueFd& fd, std::span<const std::byte> buf, int flags = 0,
        std::chrono::nanoseconds timeout = k_no_timeout) noexcept;

    [[nodiscard]] Result<std::size_t> Recv(
        const UniqueFd& fd, std::span<std::byte> buf, int flags = 0,
        std::chrono::nanoseconds timeout = k_no_timeout) noexcept;

    // Removes a file or empty directory (POSIX remove(3) semantics).
    [[nodiscard]] Result<void> Remove(const char* path,
                                      std::chrono::nanoseconds timeout = k_no_timeout) noexcept;

    [[nodiscard]] Result<void> Rename(const char* old_path, const char* new_path,
                                      unsigned flags = 0,
                                      std::chrono::nanoseconds timeout = k_no_timeout) noexcept;

    [[nodiscard]] Result<void> Sleep(std::chrono::nanoseconds duration) noexcept;

    // Fiber only. Runs `fn()` synchronously on `dst`'s scheduler loop (with no active
    // fiber on `dst`, so `fn` must not block or call fiber-only I/O directly; call
    // `dst.Spawn(...)` from inside `fn` if fiber work is needed). Suspends the calling
    // fiber on `*this` until `fn()` completes. An exception escaping `fn` terminates.
    // `dst` must outlive in-flight calls and run its loop to drain them.
    template <class Fn>
        requires std::is_invocable_r_v<void, Fn&>
    [[nodiscard]] Result<void> Call(Runtime& dst, Fn&& fn) noexcept {
        using F = std::remove_reference_t<Fn>;
        return CallImpl(dst, [](void* p) noexcept { (*static_cast<F*>(p))(); }, std::addressof(fn));
    }

    // Thread-safe (callable from any fiber or external thread). Enqueues `fn` to run
    // on this Runtime's scheduler loop (with no active fiber, so `fn` must not block
    // or call fiber-only I/O directly). An exception escaping `fn` terminates. Returns
    // false if allocation fails. Caller must ensure this Runtime outlives the call and
    // runs its loop to drain queued tasks.
    [[nodiscard]] bool Post(std::move_only_function<void()> fn) noexcept;

    // Non-blocking O(1) LIFO pop from `cls`; returns std::nullopt when that class
    // is empty or unconfigured. Not thread-safe: call on the loop thread (or before Run()).
    [[nodiscard]] std::optional<FixedBuffer> GetBuffer(SizeClass cls) noexcept;

private:
    friend void FiberMain(void*) noexcept;
    friend class FixedBuffer;
    friend class Event;

    struct RemoteTask {
        RemoteTask* next = nullptr;
        void (*run)(Runtime& rt, RemoteTask* self) noexcept = nullptr;
    };

    struct alignas(64) Inbox {
        std::atomic<RemoteTask*> head{nullptr};
        std::atomic<bool> sleeping{false};
    };

    struct BufferSlots {
        std::size_t arena_offset = 0;
        std::uint32_t capacity = 0;
        std::uint32_t free_top = 0;
        std::vector<std::uint32_t> free;  // fixed-size LIFO stack indexed by free_top
    };

    static constexpr std::size_t k_max_resume_per_tick = 256;
    static constexpr std::size_t k_max_remote_per_tick = 256;

    void ResumeReadyFibers(std::size_t max) noexcept;

    void Resume(Fiber* f) noexcept;   // scheduler -> fiber
    void Suspend() noexcept;          // fiber -> scheduler
    void Recycle(Fiber* f) noexcept;  // done fiber -> pool
    std::size_t ReapCqes() noexcept;
    void EnqueueRemote(RemoteTask* task) noexcept;
    void DrainInbox(std::size_t max) noexcept;
    [[nodiscard]] Result<void> CallImpl(Runtime& dst, void (*invoke)(void*) noexcept,
                                        void* ctx) noexcept;
    [[nodiscard]] Result<void> EnsureSqSpace(unsigned n) noexcept;
    bool ArmWake() noexcept;
    [[nodiscard]] bool IsOnOwnerThread() const noexcept;
    void ReleaseBuffer(SizeClass cls, std::uint32_t slot) noexcept;
    void CheckFixed(const FixedBuffer& buf, unsigned len, unsigned buf_off) const noexcept;

    template <std::size_t N>
    [[nodiscard]] Result<std::array<io_uring_sqe*, N>> ReserveSqes() noexcept;

    template <class Prepare>
    [[nodiscard]] Result<unsigned> DoIo(Prepare prepare,
                                        std::chrono::nanoseconds timeout = k_no_timeout) noexcept;

    StackArena stacks_;
    std::vector<Fiber> fibers_;  // fibers_[i] owns stack i; never resized
    // Fiber Pool: PushFront + PopFront (LIFO). Use the warm stacks first
    FiberList pool_;
    FiberList ready_;
    FiberList stop_waiters_;
    std::stop_token current_stop_;
    Fiber* current_ = nullptr;
    Context scheduler_;
    std::size_t live_fibers_ = 0;
    std::size_t in_flight_io_ = 0;
    std::size_t in_flight_remote_ = 0;
    std::size_t tick_budget_ = 0;
    RemoteTask* pending_remote_ = nullptr;  // scheduler-only FIFO overflow from inbox_
    BufferArena buffers_;
    std::array<BufferSlots, k_num_classes> buffer_slots_{};
    std::unique_ptr<detail::Uring> ring_;
    Inbox inbox_;
};

}  // namespace tinyio
