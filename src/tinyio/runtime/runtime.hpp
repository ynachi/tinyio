#pragma once

#include <sys/socket.h>

#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <concepts>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <new>
#include <optional>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include <liburing.h>

#include "tinyio/check.hpp"
#include "tinyio/detail/fiber.hpp"
#include "tinyio/detail/ring_buffer.hpp"
#include "tinyio/detail/timer_wheel.hpp"
#include "tinyio/error.hpp"
#include "tinyio/logging.hpp"
#include "tinyio/net/fd.hpp"
#include "tinyio/runtime/buffer_pool.hpp"

namespace tinyio {

class Timed;
struct SocketAddress;

namespace detail {
template <typename T>
class MpscQueue;
struct SchedulerAccess;
}  // namespace detail

template <class Fn>
concept FiberTask =
    std::move_constructible<std::decay_t<Fn>> && std::constructible_from<std::decay_t<Fn>, Fn> &&
    std::is_nothrow_invocable_v<std::decay_t<Fn>&, IO&>;

/// Default io uring flag
inline constexpr unsigned k_uring_default_additional_flag =
    IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN | IORING_SETUP_TASKRUN_FLAG;

/// These are mandatory base flags
inline constexpr unsigned k_uring_base_flags =
    IORING_SETUP_CQSIZE | IORING_SETUP_CLAMP | IORING_SETUP_R_DISABLED;

/// The largest length io_uring accepts for a single read or write.
inline constexpr size_t k_max_rw_len = 0x7ffff000;

/// Default io accept flags
inline constexpr int k_default_accept_flags = SOCK_NONBLOCK | SOCK_CLOEXEC;

struct IoOptions {
    // list of cpus, if empty, no pinning
    std::vector<int> worker_cpu_affinity{};

    /// Additional flags passed to io_uring
    unsigned additional_uring_flags = k_uring_default_additional_flag;

    /// Number of submission queue entries requested from io_uring.
    std::uint32_t sq_entries = 4096;

    /// Default usable stack size for newly spawned fibers. Every fiber gets at
    /// least this much (rounded up to whole pages, at least four pages); the
    /// Fiber control block is stored above it, not carved out of it. The IO
    /// constructor throws std::invalid_argument for a size too large to map.
    std::size_t stack_size = 256 * 1024;

    /// Guard bytes below each fiber stack, installed with MADV_GUARD_INSTALL
    /// (needs Linux 6.18+). An overflow into them raises SIGSEGV. 0 disables
    /// guard pages.
    std::size_t guard_size = 4096;

    /// max resume per tick
    std::size_t batch_max_size = 128;

    /// Capacity for the cross-thread post queue (rounded up to a power of two)
    std::size_t post_queue_capacity = 4096;

    // Liburing auto wakeup the kernel thread so no need to manually do it
    /// IORING_SETUP_DEFER_TASKRUN is not compatible to SQ_POLL
    /// Also, when SQ_POLL is enabled, make sure to pin work threads and kernel threads
    /// and do them on different CPUs, overwhise, the bench reveals that performance
    /// drops on throughput and latency.
    ///
    /// @warning SQPOLL without registered files (IOSQE_FIXED_FILE) has a
    /// descriptor-lifetime hazard: the kernel's sq thread submits SQEs after
    /// user code has moved on, so closing an fd before its SQE is submitted
    /// makes the kernel resolve a recycled fd number. Registered files pin
    /// the struct file and are the sanctioned fix, but measured to bring no
    /// gain to tinyio's workloads, so they were removed. Treat SQPOLL as
    /// experimental until it is reintroduced together with file registration.
    std::uint32_t sq_thread_idle_ms = 2000;
    // -1 means don't pin to a specific CPU
    int sq_thread_cpu = -1;

    /// Total number of fibers which can be recycle
    std::size_t max_idle_fibers = 1024;

    /// The runtime's fixed buffer pools: one per size class.
    ///
    /// Every entry is an independent class with its own slot size. The runtime
    /// maps each pool and registers all of them with the ring at construction;
    /// an empty list leaves the fixed-buffer API unavailable.
    ///
    /// A request never falls back to another class: a slot is only ever taken
    /// from the class whose slot size was asked for. A class with no free slot
    /// fails (Take) or parks (Acquire) instead of borrowing from a neighbour.
    ///
    /// Registered pages are pinned: without CAP_IPC_LOCK they count against
    /// RLIMIT_MEMLOCK (`ulimit -l`), and construction throws ENOMEM past it.
    std::vector<BufferPoolConfig> buffer_pools{};
};

class IO final {
    friend struct detail::SchedulerAccess;
    friend class Timed;

public:
    /// Sets up the ring (created disabled), the default stack arena and the
    /// configured buffer pools. Any thread may construct it: the thread that
    /// first calls Run() or RunUntilDone() becomes its owner. Throws on an
    /// invalid option or when the ring cannot be set up.
    explicit IO(uint32_t id, const IoOptions& opts);

    /// Destroys the runtime and releases ring resources and all fiber stacks.
    ///
    /// Production code should call Run()/RunUntilDone() until all spawned fibers
    /// complete before destruction. Remote callers must stop calling Post()
    /// before ~IO() begins.
    ~IO() noexcept;

    /// Runtime is not copyable because it uniquely owns fibers and an io_uring instance.
    IO(const IO&) = delete;

    /// Runtime is not copy-assignable because ownership is unique and stable.
    IO& operator=(const IO&) = delete;

    /// Runtime is not movable because Fiber objects store their owning Runtime address.
    IO(IO&&) = delete;

    /// Runtime is not move-assignable because address stability is part of the design.
    IO& operator=(IO&&) = delete;

    /// Spawns one stackful fiber owned by this runtime.
    ///
    /// The callable is constructed directly at the top of the fiber's stack
    /// (zero extra heap allocations even for large captures) and invoked as
    /// fn(IO&). The fiber never migrates to another Runtime.
    /// This method is owner-thread-only. It catches construction/allocation failures and
    /// returns Result.
    template <FiberTask Fn>
    [[nodiscard]] Result<FiberId> Spawn(Fn&& fn) noexcept {
        return SpawnWithStack(opts_.stack_size, std::forward<Fn>(fn));
    }

    /// Spawns one stackful fiber with at least @p stack_size usable stack
    /// bytes (rounded up to whole pages, at least four pages). 0 means
    /// IoOptions::stack_size. Returns EINVAL for a size too large to map.
    template <FiberTask Fn>
    [[nodiscard]] Result<FiberId> SpawnWithStack(const std::size_t stack_size, Fn&& fn) noexcept {
        using Task = std::decay_t<Fn>;
        TRY(fiber, AllocateFiber(stack_size));

        constexpr std::size_t k_align = std::max<std::size_t>(alignof(Task), 16U);
        const auto high = reinterpret_cast<std::uintptr_t>(fiber->stack.high);
        const auto low = reinterpret_cast<std::uintptr_t>(fiber->stack.low);
        if (sizeof(Task) > (high - low) / 2U) {
            ReleaseOrRecycleFiber(fiber);
            return Error::FailErrno(ENOMEM, "spawn");
        }

        const std::uintptr_t task_addr = (high - sizeof(Task)) & ~(k_align - 1U);
        auto* task_mem = reinterpret_cast<void*>(task_addr);

        Task* placed = nullptr;
        try {
            placed = ::new (task_mem) Task(std::forward<Fn>(fn));
        } catch (const std::bad_alloc&) {
            ReleaseOrRecycleFiber(fiber);
            return Error::FailErrno(ENOMEM, "spawn");
        } catch (...) {
            ReleaseOrRecycleFiber(fiber);
            return Error::FailErrno(EINVAL, "spawn");
        }

        fiber->task_ptr = placed;
        fiber->destroy_task = [](void* p) noexcept { static_cast<Task*>(p)->~Task(); };
        return EnqueueFiber(fiber, task_mem, &IO::FiberEntry<Task>);
    }

    /// Runs the cooperative scheduler until stop is requested.
    ///
    /// This method is owner-thread-only. It blocks the owner thread only when no fiber is
    /// ready and the runtime is waiting for io_uring completions.
    ///
    /// Run() can also return WITHOUT a stop request: after k_max_tick_errors
    /// consecutive failed ticks it stops the loop, cancels and drains like a
    /// normal stop, and returns. Tasks Post()ed after that are never run, so a
    /// supervisor that needs the worker alive has to check for this return.
    void Run(const std::stop_token& st) noexcept;

    std::size_t Id() const noexcept { return id_; }

    /// Run until all fibers have completed and the cross-thread post queue is empty.
    ///
    /// This includes tasks enqueued via Post() before or during the call.
    void RunUntilDone() noexcept;

    /// Post a callable to this IO's event loop from any thread.
    ///
    /// The callable is enqueued in a bounded MPSC ring and will be spawned
    /// as a fiber on the owner thread's next loop iteration. The owner thread is
    /// woken up via the internal eventfd if it is currently sleeping.
    ///
    /// Lifetime: a Post() still in progress when Run() stops is safe. Run()
    /// refuses new posts, then waits for in-progress ones to land before it
    /// returns, and Post() touches nothing in this IO after the task is
    /// published. Even so, no Post() may start once ~IO() has begun. An IO
    /// driven only by RunUntilDone() never closes its queue, so there every
    /// Post() must return before ~IO() begins.
    ///
    /// @return true if the task was successfully enqueued; false on OOM or when stopping.
    template <class Fn>
        requires std::constructible_from<std::move_only_function<void(IO&) noexcept>, Fn>
    [[nodiscard]] bool Post(Fn&& fn) noexcept {
        if ((post_state_.load(std::memory_order_relaxed) & k_post_closed_bit) != 0) {
            return false;
        }
        try {
            return EnqueuePost(std::move_only_function<void(IO&) noexcept>(std::forward<Fn>(fn)));
        } catch (...) {
            return false;
        }
    }

    /// Suspend the current fiber to give back the control to the runtime
    [[nodiscard]] Result<void> Yield() noexcept;

    /// Returns true when there are live fibers still owned by this runtime.
    [[nodiscard]] bool HasLiveFibers() const noexcept;

    /// Checks if we are running an operation on the thread which created this IO instance
    [[nodiscard]] bool IsOwnerThread() const noexcept {
        return std::this_thread::get_id() == owner_tid_;
    }

    /// Returns true if the runtime is currently stopping
    [[nodiscard]] bool Stopping() const noexcept {
        return stopping_.load(std::memory_order_acquire);
    }

    /// @name Fixed buffers
    ///
    /// A fixed buffer is a slot of one of the runtime's pools
    /// (IoOptions::buffer_pools). Every pool is a size class with its own slot
    /// size; the pools are registered with the ring at construction, so a read
    /// or a write can name the slot instead of an address and the kernel does
    /// not have to copy through a bounce buffer.
    ///@{

    /// The pool whose slots are @p slot_size bytes, or nullptr when the
    /// runtime has no class of that size.
    [[nodiscard]] const FixedBufferPool* BufferPool(size_t slot_size) const noexcept;

    /// How many size classes the runtime has.
    [[nodiscard]] size_t BufferPoolCount() const noexcept { return buffer_pools_.size(); }

    /// Take a slot of @p slot_size bytes without blocking.
    ///
    /// @return The slot, or EAGAIN when that class is exhausted, or ENOENT
    ///         when the runtime has no class of that size.
    /// @note Aborts when the runtime has no pool at all.
    [[nodiscard]] Result<FixedBuffer> TakeFixedBuffer(size_t slot_size) noexcept;

    /// Take a slot of @p slot_size bytes, parking the running fiber while
    /// that class is empty.
    ///
    /// The fiber wakes when a released slot of *that* class is handed to it. A
    /// full class never borrows a slot from another class: the fiber waits.
    ///
    /// Like any sync park, shutdown does not cancel it: a fiber still parked
    /// here once the runtime has quiesced waits for a lease nobody will
    /// release, and the runtime aborts (see AbortIfParkedFibers()).
    ///
    /// @return The slot, or ENOENT when the runtime has no class of that size.
    /// @note Owner-thread only, inside a fiber.
    [[nodiscard]] Result<FixedBuffer> AcquireFixedBuffer(size_t slot_size) noexcept;

    // =====
    // IO Methods
    // =====
    //
    // All IO::* methods are untimed. To bound one or more cancellable I/O
    // operations by a shared deadline, create a Timed handle via Timeout() or
    // Deadline() (e.g. `io.Timeout(500ms).Recv(...)`).
    //
    // Deadlines are tracked in the runtime's 1 ms 4-level intrusive
    // TimerWheel: arming/disarming allocates no memory and submits no SQE.
    // The kernel is only involved (one fire-and-forget ASYNC_CANCEL with
    // IOSQE_CQE_SKIP_SUCCESS) when a deadline actually expires.

    /// Return a Timed handle with a relative timeout @p d from now.
    /// Non-positive durations produce an already-expired handle.
    [[nodiscard]] Timed Timeout(std::chrono::nanoseconds d) noexcept;

    /// Return a Timed handle with an absolute steady_clock deadline @p tp.
    [[nodiscard]] Timed Deadline(std::chrono::steady_clock::time_point tp) noexcept;

    /// Write a registered region to @p fd starting at @p file_offset.
    ///
    /// Pass @p file_offset = -1 to use the file's current position.
    /// @p rw_flags are the pwritev2 flags (RWF_DSYNC and friends); they ride
    /// in the SQE's rw_flags field.
    ///
    /// @code
    /// TRY(buf, fio.TakeFixedBuffer(65536));
    /// TRY(n, fio.WriteFixed(fd, buf.Slice(4096, 8192), file_offset, RWF_DSYNC));
    /// @endcode
    [[nodiscard]] Result<uint32_t> WriteFixed(const UniqueFd& fd, ConstFixedRegion region,
                                              off_t file_offset = -1, int rw_flags = 0) noexcept;

    /// Write the whole contents of @p buf to @p fd starting at @p file_offset.
    [[nodiscard]] Result<uint32_t> WriteFixed(const UniqueFd& fd, const FixedBuffer& buf,
                                              off_t file_offset = -1, int rw_flags = 0) noexcept;

    /// Read from @p fd starting at @p file_offset into a registered region.
    ///
    /// Pass @p file_offset = -1 to use the file's current position.
    [[nodiscard]] Result<uint32_t> ReadFixed(const UniqueFd& fd, FixedRegion region,
                                             off_t file_offset = -1) noexcept;

    /// Read up to @p buf.Size() bytes from @p fd into @p buf starting at @p file_offset.
    [[nodiscard]] Result<uint32_t> ReadFixed(const UniqueFd& fd, FixedBuffer& buf,
                                             off_t file_offset = -1) noexcept;

    /// Rejects calls written for the removed (fd, buf, len) shape: an unsigned
    /// length there would otherwise bind to @p file_offset and silently read
    /// the whole slot at the wrong offset. Pass an off_t offset, or
    /// buf.Slice(0, len) for a partial transfer. A literal 0 or -1 is an int
    /// and still selects the off_t overload.
    template <std::unsigned_integral U>
    Result<uint32_t> ReadFixed(const UniqueFd&, FixedBuffer&, U) = delete;
    /// Same guard for the whole-buffer WriteFixed().
    template <std::unsigned_integral U>
    Result<uint32_t> WriteFixed(const UniqueFd&, const FixedBuffer&, U, int = 0) = delete;

    /// Read up to buf.size() bytes from @p fd into the caller-provided span @p buf.
    ///
    /// Unlike read_fixed, this works with any user buffer but requires the kernel
    /// to copy data through an intermediate bounce buffer.
    /// Pass @p offset = -1 to use the file's current position.
    ///
    /// @return Number of bytes read, or an error code.
    [[nodiscard]] Result<uint32_t> Read(const UniqueFd& fd, std::span<std::byte> buf,
                                        off_t offset = -1) noexcept {
        return ReadUntil(fd, buf, offset, 0);
    }

    /// Read exactly @p buf.size() bytes from @p fd into @p buf, retrying on short reads.
    /// Fails with EIO if EOF is reached before @p buf is filled.
    [[nodiscard]] Result<void> ReadExact(const UniqueFd& fd, std::span<std::byte> buf,
                                         off_t offset = -1) noexcept {
        return ReadExactUntil(fd, buf, offset, 0);
    }

    /// Write up to buf.size() bytes from the caller-provided span @p buf to @p fd.
    ///
    /// Pass @p offset = -1 to use the file's current position.
    ///
    /// @return Number of bytes written, or an error code.
    [[nodiscard]] Result<uint32_t> Write(const UniqueFd& fd, std::span<const std::byte> buf,
                                         off_t offset = -1) noexcept {
        return WriteUntil(fd, buf, offset, 0);
    }

    /// Write all @p buf.size() bytes from @p buf to @p fd, retrying on short writes.
    /// Fails with EIO if a write makes no progress.
    [[nodiscard]] Result<void> WriteAll(const UniqueFd& fd, std::span<const std::byte> buf,
                                        off_t offset = -1) noexcept {
        return WriteAllUntil(fd, buf, offset, 0);
    }

    /// Write the scatter-gather vector @p iovecs to @p fd starting at @p offset.
    ///
    /// Wraps pwritev2 via io_uring's WRITEV operation.
    /// Pass @p offset = -1 to use the file's current position.
    ///
    /// @return Total bytes written, or an error code.
    ///
    /// @p rw_flags are the pwritev2 flags (RWF_DSYNC and friends).
    [[nodiscard]] Result<uint32_t> Writev(const UniqueFd& fd, std::span<const iovec> iovecs,
                                          off_t offset = -1, int rw_flags = 0) noexcept {
        return WritevUntil(fd, iovecs, offset, rw_flags, 0);
    }

    /// Read the scatter-gather vector @p iovecs from @p fd starting at @p offset.
    ///
    /// Wraps preadv2 via io_uring's READV operation.
    /// Pass @p offset = -1 to use the file's current position.
    ///
    /// @return Total bytes read, or an error code.
    [[nodiscard]] Result<uint32_t> Readv(const UniqueFd& fd, std::span<const iovec> iovecs,
                                         off_t offset = -1) noexcept {
        return ReadvUntil(fd, iovecs, offset, 0);
    }

    /// Flush pending writes on @p fd to the storage device.
    ///
    /// @param fd
    /// @param datasync  If true, flushes data only (fdatasync semantics —
    ///                  metadata such as mtime may lag).  If false, flushes
    ///                  both data and metadata (fsync semantics).
    /// @return {} on success, or an error code.
    [[nodiscard]] Result<void> Fsync(const UniqueFd& fd, bool datasync = false) noexcept;

    Result<struct statx> Statx(const UniqueFd& fd, unsigned int mask) noexcept;
    Result<struct statx> Statx(const std::filesystem::path& path, unsigned int mask,
                               int flags) noexcept;

    /// Open or create the file at @p path and return a file descriptor.
    ///
    /// @param path
    /// @param flags  Standard open(2) flags such as O_RDONLY, O_CREAT | O_WRONLY.
    /// @param mode   Permission bits used when O_CREAT creates a new file.
    ///               Ignored if O_CREAT is not set.
    /// @return An owned Fd on success, or an error code (e.g. ENOENT, EACCES).
    ///
    /// @code
    /// TRY(fd, fio.Open("/var/log/app.log", O_CREAT | O_WRONLY | O_APPEND, 0644));
    /// @endcode
    [[nodiscard]] Result<UniqueFd> Open(const std::filesystem::path& path, int flags,
                                        mode_t mode = 0644) noexcept;

    /// Accept a new connection on @p server_fd, retrieving the client address.
    ///
    /// @return An owned Fd on success, or an error code.
    [[nodiscard]] Result<UniqueFd> Accept(const UniqueFd& server_fd, SocketAddress& client_addr,
                                          int flags = k_default_accept_flags) noexcept {
        return AcceptUntil(server_fd, client_addr, flags, 0);
    }

    /// Accept a new connection on @p server_fd without retrieving the client address.
    ///
    /// @return An owned Fd on success, or an error code.
    [[nodiscard]] Result<UniqueFd> Accept(const UniqueFd& server_fd,
                                          int flags = k_default_accept_flags) noexcept {
        return AcceptUntil(server_fd, flags, 0);
    }

    /// Close @p fd asynchronously via io_uring.
    ///
    /// Takes ownership of @p fd so that it is released exactly once even if the
    /// close CQE returns an error.  Callers should use std::move:
    ///
    /// @code
    /// @brief Manually close a raw file descriptor via io_uring.
    [[nodiscard]] Result<void> Close(int fd) noexcept;

    /// @brief Close an Fd via io_uring.
    [[nodiscard]] Result<void> Close(UniqueFd fd) noexcept;

    /// Remove (unlink) the file at @p path.
    [[nodiscard]] Result<void> Remove(const std::filesystem::path& path) noexcept;

    /// Rename the file from @p from to @p to.
    [[nodiscard]] Result<void> Rename(const std::filesystem::path& from,
                                      const std::filesystem::path& to) noexcept;

    /// Poll for the specified events on @p fd.
    ///
    /// @param poll_mask Standard poll(2) mask (e.g. POLLIN, POLLOUT).
    /// @return The triggered events, or an error code.
    [[nodiscard]] Result<uint32_t> Poll(const UniqueFd& fd, unsigned poll_mask) noexcept {
        return PollUntil(fd, poll_mask, 0);
    }

    /// Connect @p fd to the remote address @p addr.
    /// Note: @p addr must outlive this function call.
    [[nodiscard]] Result<void> Connect(const UniqueFd& fd, const SocketAddress& addr) noexcept {
        return ConnectUntil(fd, addr, 0);
    }

    /// Receive up to @p buf.size() bytes from a connected socket @p fd.
    ///
    /// Wraps recv(2) via io_uring's RECV operation.
    [[nodiscard]] Result<uint32_t> Recv(const UniqueFd& fd, std::span<std::byte> buf,
                                        int flags = 0) noexcept {
        return RecvUntil(fd, buf, flags, 0);
    }

    /// Receive exactly @p buf.size() bytes from socket @p fd, retrying on short
    /// reads. Rejects MSG_PEEK with EINVAL; fails with EIO if the peer closes early.
    [[nodiscard]] Result<void> RecvExact(const UniqueFd& fd, std::span<std::byte> buf,
                                         int flags = 0) noexcept {
        return RecvExactUntil(fd, buf, flags, 0);
    }

    /// Send up to @p buf.size() bytes on a connected socket @p fd.
    ///
    /// Wraps send(2) via io_uring's SEND operation. MSG_NOSIGNAL is always
    /// added to @p flags, so a write to a closed peer returns EPIPE instead of
    /// raising SIGPIPE, whatever else the caller passes.
    [[nodiscard]] Result<uint32_t> Send(const UniqueFd& fd, std::span<const std::byte> buf,
                                        int flags = 0) noexcept {
        return SendUntil(fd, buf, flags, 0);
    }

    /// Send all @p buf.size() bytes on socket @p fd, retrying on short writes.
    /// MSG_NOSIGNAL is always added, as in Send().
    [[nodiscard]] Result<void> SendAll(const UniqueFd& fd, std::span<const std::byte> buf,
                                       int flags = 0) noexcept {
        return SendAllUntil(fd, buf, flags, 0);
    }

    /// Allocate or deallocate disk space for @p fd in the range [@p offset, @p offset + @p
    /// len).
    ///
    /// @param fd
    /// @param mode  fallocate(2) mode flags (0 for a simple pre-allocation,
    ///              FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE to punch a hole, etc.).
    /// @return {} on success, or an error code.
    [[nodiscard]] Result<void> Fallocate(const UniqueFd& fd, int mode, off_t offset,
                                         off_t len) noexcept;

    /// Truncate or extend @p fd to exactly @p len bytes.
    ///
    /// Requires kernel 6.9+ and liburing 2.6+.
    /// @return {} on success, or an error code.
    [[nodiscard]] Result<void> Ftruncate(const UniqueFd& fd, off_t len) noexcept;

    /// Suspend the current fiber for the given duration.
    ///
    /// @param duration The duration to sleep for.
    /// @return {} on success, or an error code.
    [[nodiscard]] Result<void> SleepForNs(std::chrono::nanoseconds duration) noexcept;

private:
    static constexpr uint64_t k_wakeup_sentinel = 0xDEAD'C0DE'DEAD'C0DEULL;
    static constexpr uint64_t k_fiber_cancel_sentinel = 0xDEAD'C0DE'DEAD'C0CCULL;
    static constexpr uint64_t k_expired_deadline_ns = 1ULL;
    static constexpr uint64_t k_post_closed_bit = 1ULL << 63U;
    static constexpr uint64_t k_sleeping_bit = 1ULL << 62U;
    static constexpr uint64_t k_post_count_mask = ~(k_post_closed_bit | k_sleeping_bit);

    /// Consecutive tick failures tolerated before the runtime gives up on a
    /// drain. A tick error used to abandon the drain on the first one, which
    /// left operations in flight while the ring was torn down.
    static constexpr int k_max_tick_errors = 3;

    /// @name Internal scheduler hooks exposed via detail::SchedulerAccess.
    /// @note Not for application code. Owner-thread only.
    ///@{
    [[nodiscard]] detail::fiber::Fiber* RunningFiber() const noexcept { return current_fiber_; }

    /// Park the running fiber. Caller must have enqueued its wait node first.
    ///
    /// @p reason says WHAT the fiber is parked on. It costs nothing: the
    /// reason is written into the fiber that is parking, and a runtime that
    /// quiesces with parked fibers reports it instead of guessing.
    /// @note Not for application code. Owner-thread only.
    void ParkRunning(const detail::fiber::WaitKind reason) noexcept {
        TINYIO_CHECK(IsOwnerThread() && current_fiber_ != nullptr)
            << "ParkRunning called outside owner fiber";
        current_fiber_->state = detail::fiber::FiberState::waiting;
        current_fiber_->wait_kind = reason;
        SuspendFiber(current_fiber_);
    }

    /// Make a sync-parked fiber runnable again.
    /// Aborts if called on a fiber parked in IO::Syscall (WaitKind::io),
    /// preventing premature wakeup while the kernel still holds this Fiber*.
    void Unpark(detail::fiber::Fiber* f) noexcept {
        TINYIO_CHECK(f != nullptr && f->wait_kind != detail::fiber::WaitKind::io)
            << "IO::Unpark called on a fiber waiting on in-flight kernel I/O";
        f->wait_kind = detail::fiber::WaitKind::none;
        PushReady(f);
    }
    ///@}

    //
    // IO Uring management
    //
    /// Submits pending SQEs and, when nothing is runnable, sleeps until a
    /// completion arrives.
    Result<void> SubmitOrWait() noexcept;
    /// Submits the queued SQEs, surviving the transient failures the ring can
    /// produce. @p get_events selects the DEFER_TASKRUN-safe entry point.
    /// @return The number of SQEs submitted, or a negative errno.
    int SubmitSqes(bool get_events) noexcept;
    /// Flushes the kernel's CQ overflow and reaps it, after a submit failed
    /// with EBUSY/EAGAIN.
    void ReapOverflow() noexcept;
    Result<io_uring_sqe*> GetSqe() noexcept;

    Result<void> Activate() noexcept;
    /// Run a single iteration of the event loop (process kernel completions and run ready
    /// fibers).
    Result<void> Tick() noexcept;
    Result<void> ArmWakeRead() noexcept;
    void Wake() noexcept;

    /// Reaps every CQE in the ring; returns how many.
    std::size_t DrainCompletions() noexcept;
    void DrainRemote();
    void ResumeReadyFibers();

    // Aborts unless an I/O call may submit: on the owner thread, inside a
    // fiber. Both are programming errors, not runtime conditions, so they fail
    // loudly instead of returning an error a caller could ignore.
    //
    // - Another thread would corrupt the SQ ring: io_uring_get_sqe() is plain
    //   userspace memory, and SINGLE_ISSUER only rejects the submit, too late.
    //   The thread is checked first, so a foreign thread never reads
    //   current_fiber_.
    // - Outside a fiber there is nothing to suspend.
    void CheckCanSubmit(const char* op_name) const noexcept {
        TINYIO_CHECK(IsOwnerThread())
            << op_name << ": called from a thread that does not own this IO";
        TINYIO_CHECK(current_fiber_ != nullptr) << op_name << ": called outside a fiber";
    }

    // Internal executor for I/O operations: SQE acquisition, fiber suspension
    // and error mapping. With @p deadline_ns != 0, checks whether the deadline
    // already passed (ETIMEDOUT before GetSqe()) and otherwise arms the fiber
    // in the timer wheel: no extra SQE, no kernel timer. If the wheel expires
    // the op first, the resulting -ECANCELED is surfaced as ETIMEDOUT.
    template <typename T = uint32_t, typename Prep>
    Result<T> Syscall(const char* op_name, Prep&& prep, const uint64_t deadline_ns = 0) noexcept {
        CheckCanSubmit(op_name);

        if (stopping_.load(std::memory_order_relaxed)) {
            return Error::FailErrno(ECANCELED, op_name);
        }

        uint64_t now_ns = 0;
        if (deadline_ns != 0) {
            now_ns = NowNs();
            if (now_ns >= deadline_ns) {
                return Error::FailErrno(ETIMEDOUT, op_name);
            }
        }

        assert(current_fiber_->state == detail::fiber::FiberState::running);

        TRY_LOG_ERR(sqe, GetSqe(), "failed to get sqe: io ops [{}]", op_name);

        detail::fiber::Operation& op = current_fiber_->operation;
        op.timed_out = false;

        std::forward<Prep>(prep)(sqe);
        io_uring_sqe_set_data64(sqe, reinterpret_cast<__u64>(current_fiber_));

        if (deadline_ns != 0) {
            timer_wheel_->Arm(current_fiber_, deadline_ns, now_ns);
        }

        current_fiber_->state = detail::fiber::FiberState::waiting;
        current_fiber_->wait_kind = detail::fiber::WaitKind::io;
        ++inflight_ops_;

        SuspendFiber(current_fiber_);

        // On resume the fiber is always disarmed: DrainCompletions() disarms on
        // completion, ProcessExpiredTimers() on expiry.
        if (op.cqe_res < 0) {
            const int err = (op.cqe_res == -ECANCELED && op.timed_out) ? ETIMEDOUT : -op.cqe_res;
            return Error::FailErrno(err, op_name);
        }

        if constexpr (std::is_same_v<T, void>) {
            return {};
        } else {
            return static_cast<T>(op.cqe_res);
        }
    }

    [[nodiscard]] Result<uint32_t> ReadUntil(const UniqueFd& fd, std::span<std::byte> buf,
                                             off_t offset, uint64_t deadline_ns) noexcept;
    [[nodiscard]] Result<void> ReadExactUntil(const UniqueFd& fd, std::span<std::byte> buf,
                                              off_t offset, uint64_t deadline_ns) noexcept;
    [[nodiscard]] Result<uint32_t> WriteUntil(const UniqueFd& fd, std::span<const std::byte> buf,
                                              off_t offset, uint64_t deadline_ns) noexcept;
    [[nodiscard]] Result<void> WriteAllUntil(const UniqueFd& fd, std::span<const std::byte> buf,
                                             off_t offset, uint64_t deadline_ns) noexcept;
    [[nodiscard]] Result<uint32_t> ReadvUntil(const UniqueFd& fd, std::span<const iovec> iovecs,
                                              off_t offset, uint64_t deadline_ns) noexcept;
    [[nodiscard]] Result<uint32_t> WritevUntil(const UniqueFd& fd, std::span<const iovec> iovecs,
                                               off_t offset, int rw_flags,
                                               uint64_t deadline_ns) noexcept;
    [[nodiscard]] Result<UniqueFd> AcceptUntil(const UniqueFd& server_fd,
                                               SocketAddress& client_addr, int flags,
                                               uint64_t deadline_ns) noexcept;
    [[nodiscard]] Result<UniqueFd> AcceptUntil(const UniqueFd& server_fd, int flags,
                                               uint64_t deadline_ns) noexcept;
    [[nodiscard]] Result<void> ConnectUntil(const UniqueFd& fd, const SocketAddress& addr,
                                            uint64_t deadline_ns) noexcept;
    [[nodiscard]] Result<uint32_t> RecvUntil(const UniqueFd& fd, std::span<std::byte> buf,
                                             int flags, uint64_t deadline_ns) noexcept;
    [[nodiscard]] Result<void> RecvExactUntil(const UniqueFd& fd, std::span<std::byte> buf,
                                              int flags, uint64_t deadline_ns) noexcept;
    [[nodiscard]] Result<uint32_t> SendUntil(const UniqueFd& fd, std::span<const std::byte> buf,
                                             int flags, uint64_t deadline_ns) noexcept;
    [[nodiscard]] Result<void> SendAllUntil(const UniqueFd& fd, std::span<const std::byte> buf,
                                            int flags, uint64_t deadline_ns) noexcept;
    [[nodiscard]] Result<uint32_t> PollUntil(const UniqueFd& fd, unsigned poll_mask,
                                             uint64_t deadline_ns) noexcept;

    [[nodiscard]] uint64_t DeadlineFromTimeout(const std::chrono::nanoseconds d) noexcept {
        if (d.count() <= 0) {
            return k_expired_deadline_ns;
        }
        return std::max(k_expired_deadline_ns,
                        detail::SaturatingAddNs(NowNs(), static_cast<uint64_t>(d.count())));
    }

    [[nodiscard]] static uint64_t DeadlineFromTimePoint(
        const std::chrono::steady_clock::time_point tp) noexcept {
        const auto ns =
            std::chrono::duration_cast<std::chrono::nanoseconds>(tp.time_since_epoch()).count();
        return ns <= 0 ? k_expired_deadline_ns : static_cast<uint64_t>(ns);
    }

    /// Cancel every op whose wheel deadline has passed (rare path).
    void ProcessExpiredTimers() noexcept;

    /// Lazily populated monotonic timestamp for the current tick's Phase 1,
    /// avoiding repeated clock_gettime calls when many fibers arm timeouts.
    [[nodiscard]] uint64_t NowNs() noexcept {
        if (cached_now_ns_ == 0) {
            cached_now_ns_ = detail::MonotonicNowNs();
        }
        return cached_now_ns_;
    }

    [[nodiscard]] bool HasPendingPosts() const noexcept {
        return (post_state_.load(std::memory_order_acquire) & k_post_count_mask) != 0;
    }

    // -----------------------------------------------------------------------
    // 1. Owner-thread hot loop state
    // -----------------------------------------------------------------------
    alignas(64) io_uring ring_{};
    detail::context::Context scheduler_context_{};
    detail::fiber::Fiber* current_fiber_ = nullptr;
    std::size_t live_fibers_ = 0;
    std::size_t inflight_ops_ = 0;
    uint64_t cached_now_ns_ = 0;
    FiberId next_fiber_id_ = 1;
    /// Fibers waiting for CPU time, oldest first.
    detail::RingBuffer<detail::fiber::Fiber*> ready_queue_{1024};
    /// Finished fibers kept with their stack for reuse (LIFO).
    std::vector<detail::fiber::Fiber*> idle_fibers_;
    /// Per-op timeout bookkeeping. Owner-thread only (allocated separately to
    /// keep the 12 KiB wheel out of IO's hot cache lines).
    std::unique_ptr<detail::TimerWheel> timer_wheel_;
    uint64_t wake_value_{0};
    bool wake_armed_{false};
    /// When true, a tick returns instead of sleeping once the runtime has
    /// nothing left to do. RunUntilDone() and CancelAndDrain() turn this on:
    /// those callers drive their own loop and decide when to stop, so a tick
    /// must not block on a completion that can never arrive.
    bool drain_to_completion_{false};
    bool ring_initialized_{false};
    bool is_activated_{false};

    // -----------------------------------------------------------------------
    // 2. Cross-thread Post() / Wake() state (own cache line to stop false sharing)
    // -----------------------------------------------------------------------
    /// Low 62 bits: pending posted tasks; bit 62: sleeping; bit 63: closed.
    alignas(64) std::atomic<uint64_t> post_state_{0};
    /// MPSC queue for tasks posted from remote threads via Post().
    /// Drained on the owner thread inside Tick().
    std::unique_ptr<detail::MpscQueue<std::move_only_function<void(IO&) noexcept>>> post_queue_;
    int wake_fd_{-1};

    // -----------------------------------------------------------------------
    // 3. Cold configuration, lifecycle & teardown state
    // -----------------------------------------------------------------------
    alignas(64) std::atomic<bool> stopping_{false};
    std::thread::id owner_tid_;
    std::uint32_t id_;  ///< Id of the worker in a multi-threaded context
    IoOptions opts_;
    /// Every fiber this runtime owns, running, waiting or idle. Unordered:
    /// removal swaps the last fiber into the hole (Fiber::all_fibers_index).
    std::vector<detail::fiber::Fiber*> all_fibers_;
    /// The fixed buffer pools, one per size class, registered with the ring
    /// (IoOptions::buffer_pools). Held by pointer so leases stay address-stable.
    std::vector<std::unique_ptr<FixedBufferPool>> buffer_pools_;
    /// Slab-backed stack arena for default-sized fibers (and extra arenas for
    /// custom SpawnWithStack() sizes). Fibers are embedded above stack.high.
    std::unique_ptr<detail::stack::StackArena> default_stack_arena_;
    std::vector<std::unique_ptr<detail::stack::StackArena>> extra_stack_arenas_;
    [[no_unique_address]] detail::ToolFiberState scheduler_tools_{};

    [[nodiscard]] bool EnqueuePost(std::move_only_function<void(IO&) noexcept> task) noexcept;

    [[noreturn]] TIO_NOINLINE TIO_NO_SANITIZE_ADDRESS void FinishCurrentFiber(
        detail::fiber::Fiber* fiber) noexcept;
    static TIO_NOINLINE TIO_NO_SANITIZE_ADDRESS void EnterFiber(
        detail::fiber::Fiber* fiber) noexcept;

    /// Typed entry point for a fiber whose callable of type @p Task lives on its stack.
    template <class Task>
    [[noreturn]] TIO_NO_SANITIZE_ADDRESS static void FiberEntry(void* arg) noexcept {
        auto* fiber = static_cast<detail::fiber::Fiber*>(arg);
        EnterFiber(fiber);
        auto* task = static_cast<Task*>(fiber->task_ptr);
        (void)(*task)(*fiber->runtime);
        fiber->DestroyTask();
        fiber->runtime->FinishCurrentFiber(fiber);
    }

    [[nodiscard]] detail::stack::StackArena* FindOrCreateStackArena(
        std::size_t stack_size) noexcept;
    [[nodiscard]] Result<detail::fiber::Fiber*> AllocateFiber(std::size_t stack_size) noexcept;
    void ReleaseOrRecycleFiber(detail::fiber::Fiber* fiber) noexcept;
    [[nodiscard]] FiberId EnqueueFiber(detail::fiber::Fiber* fiber, void* stack_top,
                                       detail::context::EntryFn entry) noexcept;

    void PushReady(detail::fiber::Fiber* fiber) noexcept;
    [[nodiscard]] detail::fiber::Fiber* PopReady() noexcept;
    void RemoveFromAllFibers(detail::fiber::Fiber* fiber) noexcept;
    void DestroyFiber(detail::fiber::Fiber* fiber) noexcept;
    void DestroyAllFibers() noexcept;
    TIO_NOINLINE TIO_NO_SANITIZE_ADDRESS void SuspendFiber(detail::fiber::Fiber* fiber) noexcept;
    TIO_NOINLINE TIO_NO_SANITIZE_ADDRESS void ResumeFiber(detail::fiber::Fiber* fiber) noexcept;

    //
    // Other private helper methods
    //

    /// Initializes the io_uring instance and validates required opcodes.
    [[nodiscard]] Result<void> Initialize() noexcept;

    /// The pool whose slots are @p slot_size bytes, or nullptr when the
    /// runtime has no class of that size.
    [[nodiscard]] FixedBufferPool* FindPool(size_t slot_size) const noexcept;
    [[nodiscard]] Result<FixedBufferPool*> RequirePool(size_t slot_size,
                                                       const char* op_name) noexcept;

    /// Checks that @p region names a slot of one of this runtime's pools
    /// (aborts if not) and returns the transfer length; EINVAL for an empty
    /// region.
    [[nodiscard]] Result<unsigned int> FixedRegionRange(ConstFixedRegion region,
                                                        const char* op_name) const noexcept;

    /// True when @p pool is one of this runtime's pools.
    [[nodiscard]] bool OwnsPool(const FixedBufferPool* pool) const noexcept;

    /// Cancels every in-flight request with one SQE, then drives the loop to
    /// quiescence.
    void CancelAndDrain() noexcept;

    /// Runs one tick, counting consecutive failures in @p consecutive_errors.
    /// @return false once k_max_tick_errors ticks in a row have failed.
    bool TickCounted(int& consecutive_errors, const char* who) noexcept;

    /// Ticks until nothing is ready, in flight or posted. Aborts if the ticks
    /// keep failing: returning would tear the ring down under in-flight ops.
    void DriveToQuiescence(const char* who) noexcept;

    /// Aborts if a fiber is still live once the runtime has quiesced: it is
    /// parked on a sync primitive that nothing can ever signal (a deadlock).
    void AbortIfParkedFibers() const noexcept;

    void PinToCpu() const;
};

/// @brief A lightweight, copyable handle binding an IO instance to an absolute deadline.
///
/// Created via IO::Timeout() or IO::Deadline() and passed across helpers so
/// multiple I/O calls share one cumulative deadline. Disk-only operations
/// (ReadFixed, WriteFixed, Fsync) are intentionally omitted because the kernel
/// cannot cancel them once dispatched.
class Timed final {
public:
    /// Returns a copy whose deadline is tightened to at most @p d from now.
    [[nodiscard]] Timed Timeout(const std::chrono::nanoseconds d) const noexcept {
        return Timed(io_, std::min(deadline_ns_, io_->DeadlineFromTimeout(d)));
    }

    /// Returns a copy whose deadline is tightened to at most @p tp.
    [[nodiscard]] Timed Deadline(const std::chrono::steady_clock::time_point tp) const noexcept {
        return Timed(io_, std::min(deadline_ns_, IO::DeadlineFromTimePoint(tp)));
    }

    /// True once the handle's deadline has passed.
    [[nodiscard]] bool Expired() const noexcept { return io_->NowNs() >= deadline_ns_; }

    /// Time remaining until the deadline, or 0ns once expired.
    [[nodiscard]] std::chrono::nanoseconds Remaining() const noexcept {
        const uint64_t now_ns = io_->NowNs();
        if (now_ns >= deadline_ns_) {
            return std::chrono::nanoseconds::zero();
        }
        const uint64_t rem = std::min<uint64_t>(
            deadline_ns_ - now_ns, static_cast<uint64_t>(std::chrono::nanoseconds::max().count()));
        return std::chrono::nanoseconds(static_cast<std::chrono::nanoseconds::rep>(rem));
    }

    /// The underlying IO runtime.
    [[nodiscard]] IO& Io() const noexcept { return *io_; }

    /// Read up to @p buf.size() bytes before the deadline.
    /// On regular files, the deadline is only checked before submitting; on pipes,
    /// sockets, and eventfds, an expired deadline cancels the in-flight op.
    [[nodiscard]] Result<uint32_t> Read(const UniqueFd& fd, std::span<std::byte> buf,
                                        off_t offset = -1) const noexcept {
        return io_->ReadUntil(fd, buf, offset, deadline_ns_);
    }

    /// Read exactly @p buf.size() bytes before the deadline, bounding the whole transfer.
    [[nodiscard]] Result<void> ReadExact(const UniqueFd& fd, std::span<std::byte> buf,
                                         off_t offset = -1) const noexcept {
        return io_->ReadExactUntil(fd, buf, offset, deadline_ns_);
    }

    /// Write up to @p buf.size() bytes before the deadline.
    /// On regular files, the deadline is only checked before submitting; on pipes,
    /// sockets, and eventfds, an expired deadline cancels the in-flight op.
    [[nodiscard]] Result<uint32_t> Write(const UniqueFd& fd, std::span<const std::byte> buf,
                                         off_t offset = -1) const noexcept {
        return io_->WriteUntil(fd, buf, offset, deadline_ns_);
    }

    /// Write all @p buf.size() bytes before the deadline, bounding the whole transfer.
    [[nodiscard]] Result<void> WriteAll(const UniqueFd& fd, std::span<const std::byte> buf,
                                        off_t offset = -1) const noexcept {
        return io_->WriteAllUntil(fd, buf, offset, deadline_ns_);
    }

    /// Read into @p iovecs before the deadline.
    [[nodiscard]] Result<uint32_t> Readv(const UniqueFd& fd, std::span<const iovec> iovecs,
                                         off_t offset = -1) const noexcept {
        return io_->ReadvUntil(fd, iovecs, offset, deadline_ns_);
    }

    /// Write @p iovecs before the deadline.
    [[nodiscard]] Result<uint32_t> Writev(const UniqueFd& fd, std::span<const iovec> iovecs,
                                          off_t offset = -1, int rw_flags = 0) const noexcept {
        return io_->WritevUntil(fd, iovecs, offset, rw_flags, deadline_ns_);
    }

    /// Accept a connection before the deadline, retrieving @p client_addr.
    [[nodiscard]] Result<UniqueFd> Accept(const UniqueFd& server_fd, SocketAddress& client_addr,
                                          int flags = k_default_accept_flags) const noexcept {
        return io_->AcceptUntil(server_fd, client_addr, flags, deadline_ns_);
    }

    /// Accept a connection before the deadline without retrieving the client address.
    [[nodiscard]] Result<UniqueFd> Accept(const UniqueFd& server_fd,
                                          int flags = k_default_accept_flags) const noexcept {
        return io_->AcceptUntil(server_fd, flags, deadline_ns_);
    }

    /// Connect @p fd to @p addr before the deadline.
    [[nodiscard]] Result<void> Connect(const UniqueFd& fd,
                                       const SocketAddress& addr) const noexcept {
        return io_->ConnectUntil(fd, addr, deadline_ns_);
    }

    /// Receive up to @p buf.size() bytes before the deadline.
    [[nodiscard]] Result<uint32_t> Recv(const UniqueFd& fd, std::span<std::byte> buf,
                                        int flags = 0) const noexcept {
        return io_->RecvUntil(fd, buf, flags, deadline_ns_);
    }

    /// Receive exactly @p buf.size() bytes before the deadline, bounding the whole call.
    [[nodiscard]] Result<void> RecvExact(const UniqueFd& fd, std::span<std::byte> buf,
                                         int flags = 0) const noexcept {
        return io_->RecvExactUntil(fd, buf, flags, deadline_ns_);
    }

    /// Send up to @p buf.size() bytes before the deadline (always adds MSG_NOSIGNAL).
    [[nodiscard]] Result<uint32_t> Send(const UniqueFd& fd, std::span<const std::byte> buf,
                                        int flags = 0) const noexcept {
        return io_->SendUntil(fd, buf, flags, deadline_ns_);
    }

    /// Send all @p buf.size() bytes before the deadline, bounding the whole call.
    [[nodiscard]] Result<void> SendAll(const UniqueFd& fd, std::span<const std::byte> buf,
                                       int flags = 0) const noexcept {
        return io_->SendAllUntil(fd, buf, flags, deadline_ns_);
    }

    /// Poll @p fd for @p poll_mask events before the deadline.
    [[nodiscard]] Result<uint32_t> Poll(const UniqueFd& fd, unsigned poll_mask) const noexcept {
        return io_->PollUntil(fd, poll_mask, deadline_ns_);
    }

private:
    friend class IO;

    constexpr Timed(IO* io, const uint64_t deadline_ns) noexcept
        : io_(io), deadline_ns_(deadline_ns) {}

    IO* io_;
    uint64_t deadline_ns_;
};

inline Timed IO::Timeout(const std::chrono::nanoseconds d) noexcept {
    return Timed(this, DeadlineFromTimeout(d));
}

inline Timed IO::Deadline(const std::chrono::steady_clock::time_point tp) noexcept {
    return Timed(this, DeadlineFromTimePoint(tp));
}

namespace detail {
/// Narrow internal gate exposing fiber scheduling primitives to
/// synchronization primitives, fixed-buffer pools, and lifecycle tests.
struct SchedulerAccess {
    [[nodiscard]] static fiber::Fiber* RunningFiber(const IO& io) noexcept {
        return io.RunningFiber();
    }

    static void ParkRunning(IO& io, const fiber::WaitKind reason) noexcept {
        io.ParkRunning(reason);
    }

    static void Unpark(IO& io, fiber::Fiber* f) noexcept { io.Unpark(f); }

    /// Parks the calling fiber on @p waiters using a stack-allocated WaitNode.
    /// The node is unlinked before Unpark() resumes the fiber.
    static void ParkOn(IO& io, fiber::FiberWaitQueue& waiters,
                       const fiber::WaitKind reason) noexcept {
        fiber::WaitNode node{.fiber = io.RunningFiber()};
        waiters.PushBack(&node);
        io.ParkRunning(reason);
    }

    [[nodiscard]] static std::size_t DefaultStackSlabCount(const IO& io) noexcept {
        return io.default_stack_arena_->SlabCount();
    }
};
}  // namespace detail

}  // namespace tinyio