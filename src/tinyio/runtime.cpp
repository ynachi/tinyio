#include "tinyio/runtime.hpp"

#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>

#include <algorithm>
#include <array>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <stop_token>
#include <system_error>
#include <utility>
#include <vector>

#include <liburing.h>
#include <liburing/io_uring.h>

#include "tinyio/check.hpp"
#include "tinyio/context.hpp"
#include "tinyio/fiber.hpp"
#include "tinyio/fixed_buffer.hpp"
#include "tinyio/result.hpp"
#include "tinyio/uring.hpp"

namespace tinyio {

namespace {

using SteadyTimePoint = std::chrono::steady_clock::time_point;

struct IoWaiter {
    Fiber* fiber = nullptr;
    std::int32_t res = 0;
    std::uint32_t flags = 0;
};

// Distinct non-null CQE tag for the shutdown IORING_ASYNC_CANCEL_ALL SQE.
const std::byte k_cancel_tag{0};

__kernel_timespec ToKernelTimespec(SteadyTimePoint deadline) noexcept {
    __kernel_timespec ts{};
    const auto since_epoch = deadline.time_since_epoch();
    if (since_epoch <= std::chrono::steady_clock::duration::zero()) {
        return ts;
    }
    const auto secs = std::chrono::duration_cast<std::chrono::seconds>(since_epoch);
    const auto nsecs = std::chrono::duration_cast<std::chrono::nanoseconds>(since_epoch - secs);
    ts.tv_sec = static_cast<decltype(ts.tv_sec)>(secs.count());
    ts.tv_nsec = static_cast<decltype(ts.tv_nsec)>(nsecs.count());
    return ts;
}

int SubmitRing(io_uring& ring, bool blocking) noexcept {
    if (blocking) {
        return io_uring_submit_and_wait(&ring, 1);
    }
    int rc = 0;
    do {
        rc = io_uring_sq_ready(&ring) > 0 ? io_uring_submit_and_get_events(&ring)
                                          : io_uring_submit(&ring);
    } while (rc == -EINTR);
    return rc;
}

bool IsTransient(int rc) { return rc == -EINTR || rc == -EBUSY || rc == -EAGAIN; }

}  // namespace

Runtime::Runtime(UringID id, RuntimeConfig config)
    : stacks_(config.max_fibers, config.stack_size),
      fibers_(config.max_fibers),
      buffers_(config.buffer_pools),
      ring_(config.ring_cfg, id) {
    for (std::size_t i = 0; i < config.max_fibers; ++i) {
        fibers_[i].stack = stacks_[i];
        fibers_[i].rt = this;
        pool_.PushBack(&fibers_[i]);
    }

    if (buffers_.TotalBytes() > 0) {
        const auto iovs = buffers_.Chunks();
        if (const int rc = io_uring_register_buffers(&ring_.raw, iovs.data(),
                                                     static_cast<unsigned>(iovs.size()));
            rc < 0) {
            throw std::system_error(-rc, std::generic_category(),
                                    "io_uring_register_buffers failed (ENOMEM: check ulimit -l)");
        }

        for (std::size_t i = 0; i < k_num_classes; ++i) {
            const std::uint32_t count = config.buffer_pools.counts[i];
            if (count == 0) {
                continue;
            }
            BufferSlots& s = buffer_slots_[i];
            s.arena_offset = buffers_.ClassOffset(static_cast<SizeClass>(i));
            s.capacity = count;
            s.free_top = count;

            s.free.resize(count);
            for (std::uint32_t j = 0; j < count; ++j) {
                s.free[j] = count - 1U - j;  // first pops hand out 0, 1, 2, ...
            }
        }
    }
}

// What should happen if a fiber is still suspended here?
// TODO: ynachi - come back to this
Runtime::~Runtime() {
    TINYIO_CHECK(current_ == nullptr) << "Cannot destroy Runtime from inside a running fiber";
    TINYIO_CHECK(in_flight_io_ == 0) << "Runtime destroyed with in-flight I/O operations";
    TINYIO_CHECK(!cancel_in_flight_) << "Runtime destroyed with cancellation still in flight";
    TINYIO_CHECK(live_fibers_ == 0)
        << "Runtime destroyed while fibers are still alive (did you forget Run()?)";
    for (const auto& s : buffer_slots_) {
        TINYIO_CHECK(s.free_top == s.capacity)
            << (s.capacity - s.free_top) << " FixedBuffer(s) outlive their Runtime";
    }
}

bool Runtime::Spawn(std::move_only_function<void()> fn) noexcept {
    TINYIO_CHECK(fn) << "Cannot spawn an empty function";
    // Get a fiber from the pool, remember stack_[i] is linked to fibers_[i]
    // So no need to separately try to get a stack frame
    Fiber* f = pool_.PopFront();
    if (f == nullptr) {
        // the is no more space left in the pool
        return false;
    }
    assert(!f->done && "We should not be able to pop a running fiber");

    f->fn = std::move(fn);
    f->ctx = ForgeStack(f->stack, FiberMain, f);

    ++live_fibers_;
    ready_.PushBack(f);
    return true;
}

void Runtime::Run(std::stop_token st) {
    TINYIO_CHECK(current_ == nullptr) << "Cannot call Run() from inside a running fiber";
    // activate the ring first
    ring_.Activate();

    struct StopReset {
        bool& flag;
        ~StopReset() { flag = false; }
    } stop_reset{stopping_};

    std::stop_callback on_stop(st, [this] { ring_.Wake(); });
    bool cancel_issued = false;

    // TODO: ynachi - set CPU affinity and ring owner thread here if needed
    for (;;) {
        if (st.stop_requested()) {
            stopping_ = true;
        }

        ResumeReadyFibers(k_max_resume_per_tick);

        if (st.stop_requested()) {
            stopping_ = true;
        }

        if (stopping_ && !cancel_issued) {
            if (in_flight_io_ == 0) {
                cancel_issued = true;
            } else if (CancelAllInFlight()) {
                cancel_issued = true;
            }
        }

        const bool may_get_work = st.stop_possible() && !stopping_;
        if (live_fibers_ == 0 && !may_get_work) {
            if (ring_.wake_armed || cancel_in_flight_) {
                ReapCqes();
            }
            if (!ring_.wake_armed && !cancel_in_flight_) {
                break;
            }
            if (ring_.wake_armed && !cancel_in_flight_) {
                ring_.Wake();  // self-complete the armed wake_fd read on this tick, then exit clean
            }
        }

        assert((live_fibers_ == 0 || !ready_.Empty() || in_flight_io_ > 0) &&
               "Deadlock: live fibers exist, but none are ready and no I/O is in flight");

        const auto nothing_todo = [this] {
            return ready_.Empty() && io_uring_cq_ready(&ring_.raw) == 0;
        };

        // Never sleep without a wake read in flight if stop can still arrive.
        bool should_block = nothing_todo();
        if (should_block && may_get_work) {
            should_block = ArmWake() && nothing_todo();
        }
        const int rc = SubmitRing(ring_.raw, should_block);
        ReapCqes();

        TINYIO_CHECK(rc >= 0 || IsTransient(rc))
            << "io_uring submit failed " << ErrorMessage(static_cast<std::errc>(-rc));
    }
}

template <std::size_t N>
Result<std::array<io_uring_sqe*, N>> Runtime::ReserveSqes() noexcept {
    static_assert(N > 0);
    if (auto ok = EnsureSqSpace(N); !ok) [[unlikely]] {
        return Err(ok.error());
    }
    std::array<io_uring_sqe*, N> sqes{};
    for (std::size_t i = 0; i < N; ++i) {
        sqes[i] = io_uring_get_sqe(&ring_.raw);
        assert(sqes[i] != nullptr);
    }
    return sqes;
}

template <class Prepare>
Result<unsigned> Runtime::DoIo(Prepare prepare, std::optional<SteadyTimePoint> deadline) noexcept {
    TINYIO_CHECK(current_ != nullptr) << "I/O must only be called from a running fiber";
    if (stopping_) [[unlikely]] {
        return Err(std::errc::operation_canceled);
    }

    if (!deadline.has_value()) {
        auto sqes = ReserveSqes<1>();
        if (!sqes) {
            return Err(sqes.error());
        }

        // Lives on this fiber's stack until the CQE arrives.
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

    auto sqes = ReserveSqes<2>();
    if (!sqes) {
        return Err(sqes.error());
    }

    // All three live on this fiber's stack until both CQEs arrive (Rule 2).
    IoWaiter op_waiter{.fiber = current_};
    IoWaiter timeout_waiter{.fiber = current_};
    __kernel_timespec ts = ToKernelTimespec(*deadline);

    io_uring_sqe* op_sqe = (*sqes)[0];
    prepare(op_sqe);
    op_sqe->flags |= IOSQE_IO_LINK;
    io_uring_sqe_set_data(op_sqe, &op_waiter);

    io_uring_sqe* timeout_sqe = (*sqes)[1];
    io_uring_prep_link_timeout(timeout_sqe, &ts, IORING_TIMEOUT_ABS);
    io_uring_sqe_set_data(timeout_sqe, &timeout_waiter);

    in_flight_io_ += 2;
    current_->pending_cqes += 2;
    Suspend();

    if (op_waiter.res < 0) {
        if (op_waiter.res == -ECANCELED && timeout_waiter.res == -ETIME) {
            return Err(std::errc::timed_out);
        }
        return Errno(-op_waiter.res);
    }
    return static_cast<unsigned>(op_waiter.res);
}

Result<UniqueFd> Runtime::Open(const char* path, int flags, mode_t mode,
                               std::optional<SteadyTimePoint> deadline) noexcept {
    assert(path != nullptr);
    auto r = DoIo(
        [&](io_uring_sqe* sqe) noexcept {
            io_uring_prep_openat(sqe, AT_FDCWD, path, flags | O_CLOEXEC, mode);
        },
        deadline);
    if (!r) {
        return Err(r.error());
    }
    return UniqueFd{static_cast<int>(*r)};
}

Result<UniqueFd> Runtime::Accept(const UniqueFd& listener, SocketAddress* peer,
                                 std::optional<SteadyTimePoint> deadline) noexcept {
    assert(listener.Valid());
    sockaddr* addr = nullptr;
    socklen_t* len = nullptr;
    if (peer != nullptr) {
        *peer = SocketAddress{};
        peer->len = sizeof(peer->raw);
        addr = peer->MutableData();
        len = &peer->len;
    }
    auto r = DoIo(
        [&](io_uring_sqe* sqe) noexcept {
            io_uring_prep_accept(sqe, listener.Get(), addr, len, SOCK_CLOEXEC);
        },
        deadline);
    if (!r) {
        return Err(r.error());
    }
    return UniqueFd{static_cast<int>(*r)};
}

Result<UniqueFd> Runtime::Connect(const SocketAddress& addr,
                                  std::optional<SteadyTimePoint> deadline) noexcept {
    TINYIO_CHECK(current_ != nullptr) << "I/O must only be called from a running fiber";
    assert(addr.Len() > 0);
    if (stopping_) [[unlikely]] {
        return Err(std::errc::operation_canceled);
    }
    const int raw_fd = ::socket(addr.Family(), SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (raw_fd < 0) {
        return Errno(errno);
    }
    UniqueFd sock{raw_fd};
    constexpr int k_one = 1;
    if (::setsockopt(sock.Get(), IPPROTO_TCP, TCP_NODELAY, &k_one, sizeof(k_one)) < 0) {
        return Errno(errno);
    }
    auto r = DoIo(
        [&](io_uring_sqe* sqe) noexcept {
            io_uring_prep_connect(sqe, sock.Get(), addr.Data(), addr.Len());
        },
        deadline);
    if (!r) {
        return Err(r.error());
    }
    return sock;
}

Result<void> Runtime::Close(UniqueFd fd) noexcept {
    if (!fd.Valid()) {
        return {};
    }
    auto r = DoIo([&](io_uring_sqe* sqe) noexcept { io_uring_prep_close(sqe, fd.Release()); });
    if (!r) {
        return Err(r.error());
    }
    return {};
}

Result<unsigned> Runtime::Read(const UniqueFd& fd, FixedBuffer& buf, unsigned len,
                               std::uint64_t offset, unsigned buf_off,
                               std::optional<SteadyTimePoint> deadline) noexcept {
    assert(fd.Valid());
    CheckFixed(buf, len, buf_off);
    return DoIo(
        [&](io_uring_sqe* sqe) noexcept {
            io_uring_prep_read_fixed(sqe, fd.Get(), buf.data_ + buf_off, len, offset,
                                     buf.buf_index_);
        },
        deadline);
}

Result<unsigned> Runtime::Write(const UniqueFd& fd, const FixedBuffer& buf, unsigned len,
                                std::uint64_t offset, unsigned buf_off,
                                std::optional<SteadyTimePoint> deadline) noexcept {
    assert(fd.Valid());
    CheckFixed(buf, len, buf_off);
    return DoIo(
        [&](io_uring_sqe* sqe) noexcept {
            io_uring_prep_write_fixed(sqe, fd.Get(), buf.data_ + buf_off, len, offset,
                                      buf.buf_index_);
        },
        deadline);
}

Result<void> Runtime::Fsync(const UniqueFd& fd, bool datasync,
                            std::optional<SteadyTimePoint> deadline) noexcept {
    assert(fd.Valid());
    const unsigned flags = datasync ? IORING_FSYNC_DATASYNC : 0U;
    auto r = DoIo([&](io_uring_sqe* sqe) noexcept { io_uring_prep_fsync(sqe, fd.Get(), flags); },
                  deadline);
    if (!r) {
        return Err(r.error());
    }
    return {};
}

Result<void> Runtime::Ftruncate(const UniqueFd& fd, std::uint64_t length,
                                std::optional<SteadyTimePoint> deadline) noexcept {
    assert(fd.Valid());
    auto r = DoIo(
        [&](io_uring_sqe* sqe) noexcept {
            io_uring_prep_ftruncate(sqe, fd.Get(), static_cast<loff_t>(length));
        },
        deadline);
    if (!r) {
        return Err(r.error());
    }
    return {};
}

Result<std::size_t> Runtime::Send(const UniqueFd& fd, std::span<const std::byte> buf, int flags,
                                  std::optional<SteadyTimePoint> deadline) noexcept {
    assert(fd.Valid());
    const std::size_t len =
        std::min<std::size_t>(buf.size(), std::numeric_limits<std::int32_t>::max());
    auto r = DoIo(
        [&](io_uring_sqe* sqe) noexcept {
            io_uring_prep_send(sqe, fd.Get(), buf.data(), len, flags | MSG_NOSIGNAL);
        },
        deadline);
    if (!r) {
        return Err(r.error());
    }
    return std::size_t{*r};
}

Result<std::size_t> Runtime::Recv(const UniqueFd& fd, std::span<std::byte> buf, int flags,
                                  std::optional<SteadyTimePoint> deadline) noexcept {
    assert(fd.Valid());
    const std::size_t len =
        std::min<std::size_t>(buf.size(), std::numeric_limits<std::int32_t>::max());
    auto r = DoIo(
        [&](io_uring_sqe* sqe) noexcept {
            io_uring_prep_recv(sqe, fd.Get(), buf.data(), len, flags);
        },
        deadline);
    if (!r) {
        return Err(r.error());
    }
    return std::size_t{*r};
}

Result<void> Runtime::Remove(const char* path, std::optional<SteadyTimePoint> deadline) noexcept {
    assert(path != nullptr);
    auto r =
        DoIo([&](io_uring_sqe* sqe) noexcept { io_uring_prep_unlink(sqe, path, 0); }, deadline);
    if (!r && r.error() == std::errc::is_a_directory) {
        r = DoIo([&](io_uring_sqe* sqe) noexcept { io_uring_prep_unlink(sqe, path, AT_REMOVEDIR); },
                 deadline);
    }
    if (!r) {
        return Err(r.error());
    }
    return {};
}

Result<void> Runtime::Rename(const char* old_path, const char* new_path, unsigned flags,
                             std::optional<SteadyTimePoint> deadline) noexcept {
    assert(old_path != nullptr && new_path != nullptr);
    auto r = DoIo(
        [&](io_uring_sqe* sqe) noexcept {
            io_uring_prep_renameat(sqe, AT_FDCWD, old_path, AT_FDCWD, new_path, flags);
        },
        deadline);
    if (!r) {
        return Err(r.error());
    }
    return {};
}

Result<void> Runtime::Sleep(std::chrono::nanoseconds duration) noexcept {
    TINYIO_CHECK(current_ != nullptr) << "I/O must only be called from a running fiber";
    if (stopping_) [[unlikely]] {
        return Err(std::errc::operation_canceled);
    }
    if (duration <= std::chrono::nanoseconds::zero()) {
        Yield();
        return {};
    }
    const auto secs = std::chrono::duration_cast<std::chrono::seconds>(duration);
    const auto nsecs = duration - secs;
    __kernel_timespec ts{};
    ts.tv_sec = static_cast<decltype(ts.tv_sec)>(secs.count());
    ts.tv_nsec = static_cast<decltype(ts.tv_nsec)>(nsecs.count());
    auto r = DoIo([&](io_uring_sqe* sqe) noexcept { io_uring_prep_timeout(sqe, &ts, 0, 0); });
    if (!r && r.error() != std::errc::stream_timeout) {
        return Err(r.error());
    }
    return {};
}

void FixedBuffer::Reset() noexcept {
    if (rt_ != nullptr) {
        data_ = nullptr;
        std::exchange(rt_, nullptr)->ReleaseBuffer(cls_, slot_);
    }
}

std::optional<FixedBuffer> Runtime::GetBuffer(SizeClass cls) noexcept {
    const std::size_t idx = ClassIndex(cls);
    assert(idx < k_num_classes);

    BufferSlots& s = buffer_slots_[idx];
    if (s.free_top == 0) [[unlikely]] {
        return std::nullopt;
    }

    const std::uint32_t slot = s.free[--s.free_top];
    const std::size_t byte_off = s.arena_offset + (std::size_t{slot} << k_class_shifts[idx]);
    return FixedBuffer(this, buffers_.Base() + byte_off, slot,
                       static_cast<std::uint16_t>(byte_off >> k_reg_chunk_shift), cls);
}

void Runtime::ReleaseBuffer(SizeClass cls, std::uint32_t slot) noexcept {
    const std::size_t idx = ClassIndex(cls);
    assert(idx < k_num_classes);

    BufferSlots& s = buffer_slots_[idx];
    assert(slot < s.capacity && s.free_top < s.capacity);
    s.free[s.free_top++] = slot;
}

void Runtime::CheckFixed([[maybe_unused]] const FixedBuffer& buf, [[maybe_unused]] unsigned len,
                         [[maybe_unused]] unsigned buf_off) const noexcept {
    assert(buf.rt_ == this && "FixedBuffer is empty or belongs to another Runtime");
    assert(buf_off <= ClassBytes(buf.cls_) && len <= ClassBytes(buf.cls_) - buf_off &&
           "buf_off + len exceeds FixedBuffer slot size");
}

bool Runtime::ArmWake() noexcept {
    if (ring_.wake_armed) {
        return true;
    }

    auto sqes = ReserveSqes<1>();
    if (!sqes) {
        return false;  // busy ring: stay awake and retry at the next tick
    }
    io_uring_sqe* sqe = (*sqes)[0];
    io_uring_prep_read(sqe, ring_.wake_fd, &ring_.wake_buf, sizeof(ring_.wake_buf), 0);
    io_uring_sqe_set_data(sqe, nullptr);
    ring_.wake_armed = true;
    return true;
}

bool Runtime::CancelAllInFlight() noexcept {
    if (io_uring_sq_ready(&ring_.raw) > 0) {
        int rc = 0;
        do {
            rc = io_uring_submit(&ring_.raw);
        } while (rc == -EINTR);
        if (rc < 0 && !IsTransient(rc)) {
            return false;
        }
    }

    auto sqes = ReserveSqes<1>();
    if (!sqes) {
        return false;
    }
    io_uring_sqe* sqe = (*sqes)[0];
    io_uring_prep_cancel64(sqe, 0, IORING_ASYNC_CANCEL_ALL | IORING_ASYNC_CANCEL_ANY);
    io_uring_sqe_set_data(sqe, const_cast<std::byte*>(&k_cancel_tag));
    cancel_in_flight_ = true;
    return true;
}

void Runtime::ResumeReadyFibers(std::size_t max) noexcept {
    assert(current_ == nullptr);

    const std::size_t to_resume = std::min(max, ready_.Size());
    for (std::size_t i = 0; i < to_resume; ++i) {
        Fiber* f = ready_.PopFront();
        assert(f != nullptr);
        Resume(f);
    }
}

void Runtime::Yield() noexcept {
    TINYIO_CHECK(current_ != nullptr) << "Yield must only be called from a running fiber";
    ready_.PushBack(current_);
    Suspend();
}

void Runtime::Resume(Fiber* f) noexcept {
    assert(current_ == nullptr && "Resume must only be called from the scheduler");
    assert(f != nullptr && f->rt == this);
    assert(!f->done && "Cannot resume a completed fiber");
    assert(f->pending_cqes == 0 && "Cannot resume a fiber with pending CQEs");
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
    assert(f != nullptr && f->rt == this);
    assert(!f->fn && "FiberMain must release the captures");
    assert(f->done && "Cannot recycle a fiber before it finishes");
    assert(f->pending_cqes == 0 && "Cannot recycle a fiber with pending CQEs");
    assert(f->next == nullptr && "Cannot recycle a fiber still linked in a list");
    assert(live_fibers_ > 0);

    f->done = false;
    --live_fibers_;
    // LIFO: keeps the warmest stack pages hot in cache/RAM
    pool_.PushFront(f);

    assert(pool_.Size() + live_fibers_ == fibers_.size());
}

std::size_t Runtime::ReapCqes() noexcept {
    unsigned head = 0;
    io_uring_cqe* cqe = nullptr;
    unsigned reaped = 0;

    io_uring_for_each_cqe(&ring_.raw, head, cqe) {
        ++reaped;

        void* const raw_data = io_uring_cqe_get_data(cqe);
        if (raw_data == nullptr) {
            // Internal runtime wakeup (stop_token eventfd).
            ring_.wake_armed = false;
            continue;
        }
        if (raw_data == &k_cancel_tag) {
            assert(cancel_in_flight_);
            cancel_in_flight_ = false;
            continue;
        }

        auto* waiter = static_cast<IoWaiter*>(raw_data);

        assert(in_flight_io_ > 0);
        --in_flight_io_;

        waiter->res = cqe->res;
        waiter->flags = cqe->flags;

        Fiber* f = waiter->fiber;
        assert(f != nullptr && f->rt == this);
        assert(f != current_ && "Rule 2/6 violation: running fiber cannot receive a CQE");
        assert(f->pending_cqes > 0);

        if (--f->pending_cqes == 0) {
            ready_.PushBack(f);
        }
    }

    io_uring_cq_advance(&ring_.raw, reaped);  // single release-store advances CQ head
    return reaped;
}

Result<void> Runtime::EnsureSqSpace(unsigned n) noexcept {
    assert(n > 0);
    if (n > ring_.raw.sq.ring_entries) [[unlikely]] {
        return Err(std::errc::invalid_argument);
    }
    if (io_uring_sq_space_left(&ring_.raw) >= n) [[likely]] {
        return {};
    }

    int rc = 0;
    for (int attempt = 0; attempt < 2; ++attempt) {
        do {
            rc = io_uring_submit(&ring_.raw);
        } while (rc == -EINTR);

        if (io_uring_sq_space_left(&ring_.raw) >= n) {
            return {};
        }
        ReapCqes();
    }

    return Errno(rc < 0 ? -rc : EBUSY);
}

}  // namespace tinyio
