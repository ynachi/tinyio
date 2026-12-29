#include "tinyio/runtime.hpp"

#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <stop_token>
#include <system_error>
#include <thread>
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

struct IoWaiter {
    Fiber* fiber = nullptr;
    std::int32_t res = 0;
    std::uint32_t flags = 0;
};

__kernel_timespec ToKernelTimespec(std::chrono::nanoseconds duration) noexcept {
    duration =
        std::max(duration, std::chrono::nanoseconds::zero());  // the kernel rejects negatives
    const auto secs = std::chrono::duration_cast<std::chrono::seconds>(duration);
    __kernel_timespec ts{};
    ts.tv_sec = static_cast<decltype(ts.tv_sec)>(secs.count());
    ts.tv_nsec = static_cast<decltype(ts.tv_nsec)>((duration - secs).count());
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

Runtime::Runtime(RuntimeConfig config)
    : stacks_(config.max_fibers, config.stack_size),
      fibers_(config.max_fibers),
      buffers_(config.buffer_pools),
      ring_(std::make_unique<detail::Uring>(config.ring_cfg)) {
    for (std::size_t i = 0; i < config.max_fibers; ++i) {
        fibers_[i].stack = stacks_[i];
        fibers_[i].rt = this;
        pool_.PushBack(&fibers_[i]);
    }

    if (buffers_.TotalBytes() > 0) {
        const auto iovs = buffers_.Chunks();
        if (const int rc = io_uring_register_buffers(&ring_->raw, iovs.data(),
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
    TINYIO_CHECK(in_flight_remote_ == 0) << "Runtime destroyed with in-flight remote calls";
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
    ring_->Activate();
    current_stop_ = st;

    std::stop_callback on_stop(st, [this] { ring_->Wake(); });

    // TODO: ynachi - set CPU affinity and ring owner thread here if needed
    for (;;) {
        DrainInbox(k_max_remote_per_tick);
        ResumeReadyFibers(k_max_resume_per_tick);

        const bool may_get_work = st.stop_possible() && !st.stop_requested();
        if (!may_get_work && !stop_waiters_.Empty()) {
            while (Fiber* f = stop_waiters_.PopFront()) {
                ready_.PushBack(f);
            }
        }
        const auto inbox_empty = [this] {
            return pending_remote_ == nullptr &&
                   inbox_.head.load(std::memory_order_relaxed) == nullptr;
        };
        if (live_fibers_ == 0 && inbox_empty() && !may_get_work) {
            if (ring_->wake_armed) {
                ReapCqes();
            }
            if (inbox_.head.load(std::memory_order_acquire) != nullptr) {
                continue;
            }
            if (!ring_->wake_armed) {
                break;
            }
            ring_->Wake();  // self-complete the armed wake_fd read on this tick, then exit clean
        }

        // A fiber parked in WaitForStop() or Call() is not deadlocked.
        assert((live_fibers_ == 0 || !ready_.Empty() || !inbox_empty() || in_flight_io_ > 0 ||
                in_flight_remote_ > 0 || (may_get_work && !stop_waiters_.Empty())) &&
               "Deadlock: live fibers exist, but none are ready and no I/O is in flight");

        const auto nothing_todo = [this, &inbox_empty] {
            return ready_.Empty() && inbox_empty() && io_uring_cq_ready(&ring_->raw) == 0;
        };

        // Never sleep without a wake read in flight if stop or remote messages can arrive.
        bool should_block = nothing_todo();
        const bool need_wake = may_get_work || in_flight_remote_ > 0;
        if (should_block && need_wake) {
            if (ArmWake()) {
                inbox_.sleeping.store(true, std::memory_order_relaxed);
                std::atomic_thread_fence(std::memory_order_seq_cst);
                should_block = ready_.Empty() &&
                               inbox_.head.load(std::memory_order_acquire) == nullptr &&
                               io_uring_cq_ready(&ring_->raw) == 0;
                if (!should_block) {
                    inbox_.sleeping.store(false, std::memory_order_relaxed);
                }
            } else {
                should_block = false;
            }
        }
        const int rc = SubmitRing(ring_->raw, should_block);
        if (should_block) {
            inbox_.sleeping.store(false, std::memory_order_relaxed);
        }
        ReapCqes();

        TINYIO_CHECK(rc >= 0 || IsTransient(rc))
            << "io_uring submit failed " << ErrorMessage(static_cast<std::errc>(-rc));
    }

    current_stop_ = {};
}

template <std::size_t N>
Result<std::array<io_uring_sqe*, N>> Runtime::ReserveSqes() noexcept {
    static_assert(N > 0);
    if (auto ok = EnsureSqSpace(N); !ok) [[unlikely]] {
        return Err(ok.error());
    }
    std::array<io_uring_sqe*, N> sqes{};
    for (std::size_t i = 0; i < N; ++i) {
        sqes[i] = io_uring_get_sqe(&ring_->raw);
        assert(sqes[i] != nullptr);
    }
    return sqes;
}

template <class Prepare>
Result<unsigned> Runtime::DoIo(Prepare prepare, std::chrono::nanoseconds timeout) noexcept {
    TINYIO_CHECK(current_ != nullptr) << "I/O must only be called from a running fiber";

    if (timeout == k_no_timeout) {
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
    __kernel_timespec ts = ToKernelTimespec(timeout);

    io_uring_sqe* op_sqe = (*sqes)[0];
    prepare(op_sqe);
    op_sqe->flags |= IOSQE_IO_LINK;
    io_uring_sqe_set_data(op_sqe, &op_waiter);

    io_uring_sqe* timeout_sqe = (*sqes)[1];
    io_uring_prep_link_timeout(timeout_sqe, &ts, 0);
    io_uring_sqe_set_data(timeout_sqe, &timeout_waiter);

    in_flight_io_ += 2;
    current_->pending_cqes += 2;
    Suspend();

    if (op_waiter.res < 0) {
        if (timeout_waiter.res == -ETIME) {
            return Err(std::errc::timed_out);
        }
        return Errno(-op_waiter.res);
    }
    return static_cast<unsigned>(op_waiter.res);
}

Result<UniqueFd> Runtime::Open(const char* path, int flags, mode_t mode,
                               std::chrono::nanoseconds timeout) noexcept {
    assert(path != nullptr);
    auto r = DoIo(
        [&](io_uring_sqe* sqe) noexcept {
            io_uring_prep_openat(sqe, AT_FDCWD, path, flags | O_CLOEXEC, mode);
        },
        timeout);
    if (!r) {
        return Err(r.error());
    }
    return UniqueFd{static_cast<int>(*r)};
}

Result<UniqueFd> Runtime::Accept(const UniqueFd& listener, SocketAddress* peer,
                                 std::chrono::nanoseconds timeout) noexcept {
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
        timeout);
    if (!r) {
        return Err(r.error());
    }
    return UniqueFd{static_cast<int>(*r)};
}

Result<UniqueFd> Runtime::Connect(const SocketAddress& addr,
                                  std::chrono::nanoseconds timeout) noexcept {
    TINYIO_CHECK(current_ != nullptr) << "I/O must only be called from a running fiber";
    assert(addr.Len() > 0);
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
        timeout);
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

Result<unsigned> Runtime::Cancel(const UniqueFd& fd) noexcept {
    assert(fd.Valid());
    auto r = DoIo([&](io_uring_sqe* sqe) noexcept {
        io_uring_prep_cancel_fd(sqe, fd.Get(), IORING_ASYNC_CANCEL_ALL);
    });
    if (!r && (r.error() == std::errc::no_such_file_or_directory ||
               r.error() == std::errc::connection_already_in_progress)) {
        return 0U;
    }
    return r;
}

Result<unsigned> Runtime::CancelAll() noexcept {
    auto r = DoIo([](io_uring_sqe* sqe) noexcept {
        io_uring_prep_cancel(sqe, nullptr,
                             static_cast<int>(IORING_ASYNC_CANCEL_ALL | IORING_ASYNC_CANCEL_ANY));
    });
    if (!r && (r.error() == std::errc::no_such_file_or_directory ||
               r.error() == std::errc::connection_already_in_progress)) {
        return 0U;
    }
    return r;
}

bool Runtime::WaitForStop() noexcept {
    TINYIO_CHECK(current_ != nullptr) << "WaitForStop must only be called from a running fiber";
    if (!current_stop_.stop_possible() || current_stop_.stop_requested()) {
        return current_stop_.stop_requested();
    }
    stop_waiters_.PushBack(current_);
    Suspend();
    return current_stop_.stop_requested();
}

Result<unsigned> Runtime::Read(const UniqueFd& fd, FixedBuffer& buf, unsigned len,
                               std::uint64_t offset, unsigned buf_off,
                               std::chrono::nanoseconds timeout) noexcept {
    assert(fd.Valid());
    CheckFixed(buf, len, buf_off);
    return DoIo(
        [&](io_uring_sqe* sqe) noexcept {
            io_uring_prep_read_fixed(sqe, fd.Get(), buf.data_ + buf_off, len, offset,
                                     buf.buf_index_);
        },
        timeout);
}

Result<unsigned> Runtime::Write(const UniqueFd& fd, const FixedBuffer& buf, unsigned len,
                                std::uint64_t offset, unsigned buf_off,
                                std::chrono::nanoseconds timeout) noexcept {
    assert(fd.Valid());
    CheckFixed(buf, len, buf_off);
    return DoIo(
        [&](io_uring_sqe* sqe) noexcept {
            io_uring_prep_write_fixed(sqe, fd.Get(), buf.data_ + buf_off, len, offset,
                                      buf.buf_index_);
        },
        timeout);
}

Result<void> Runtime::Fsync(const UniqueFd& fd, bool datasync,
                            std::chrono::nanoseconds timeout) noexcept {
    assert(fd.Valid());
    const unsigned flags = datasync ? IORING_FSYNC_DATASYNC : 0U;
    auto r = DoIo([&](io_uring_sqe* sqe) noexcept { io_uring_prep_fsync(sqe, fd.Get(), flags); },
                  timeout);
    if (!r) {
        return Err(r.error());
    }
    return {};
}

Result<void> Runtime::Ftruncate(const UniqueFd& fd, std::uint64_t length,
                                std::chrono::nanoseconds timeout) noexcept {
    assert(fd.Valid());
    auto r = DoIo(
        [&](io_uring_sqe* sqe) noexcept {
            io_uring_prep_ftruncate(sqe, fd.Get(), static_cast<loff_t>(length));
        },
        timeout);
    if (!r) {
        return Err(r.error());
    }
    return {};
}

Result<std::size_t> Runtime::Send(const UniqueFd& fd, std::span<const std::byte> buf, int flags,
                                  std::chrono::nanoseconds timeout) noexcept {
    assert(fd.Valid());
    const std::size_t len =
        std::min<std::size_t>(buf.size(), std::numeric_limits<std::int32_t>::max());
    auto r = DoIo(
        [&](io_uring_sqe* sqe) noexcept {
            io_uring_prep_send(sqe, fd.Get(), buf.data(), len, flags | MSG_NOSIGNAL);
        },
        timeout);
    if (!r) {
        return Err(r.error());
    }
    return std::size_t{*r};
}

Result<std::size_t> Runtime::Recv(const UniqueFd& fd, std::span<std::byte> buf, int flags,
                                  std::chrono::nanoseconds timeout) noexcept {
    assert(fd.Valid());
    const std::size_t len =
        std::min<std::size_t>(buf.size(), std::numeric_limits<std::int32_t>::max());
    auto r = DoIo(
        [&](io_uring_sqe* sqe) noexcept {
            io_uring_prep_recv(sqe, fd.Get(), buf.data(), len, flags);
        },
        timeout);
    if (!r) {
        return Err(r.error());
    }
    return std::size_t{*r};
}

Result<void> Runtime::Remove(const char* path, std::chrono::nanoseconds timeout) noexcept {
    assert(path != nullptr);
    auto r = DoIo([&](io_uring_sqe* sqe) noexcept { io_uring_prep_unlink(sqe, path, 0); }, timeout);
    if (!r && r.error() == std::errc::is_a_directory) {
        r = DoIo([&](io_uring_sqe* sqe) noexcept { io_uring_prep_unlink(sqe, path, AT_REMOVEDIR); },
                 timeout);
    }
    if (!r) {
        return Err(r.error());
    }
    return {};
}

Result<void> Runtime::Rename(const char* old_path, const char* new_path, unsigned flags,
                             std::chrono::nanoseconds timeout) noexcept {
    assert(old_path != nullptr && new_path != nullptr);
    auto r = DoIo(
        [&](io_uring_sqe* sqe) noexcept {
            io_uring_prep_renameat(sqe, AT_FDCWD, old_path, AT_FDCWD, new_path, flags);
        },
        timeout);
    if (!r) {
        return Err(r.error());
    }
    return {};
}

Result<void> Runtime::Sleep(std::chrono::nanoseconds duration) noexcept {
    TINYIO_CHECK(current_ != nullptr) << "I/O must only be called from a running fiber";
    if (duration <= std::chrono::nanoseconds::zero()) {
        Yield();
        return {};
    }
    __kernel_timespec ts = ToKernelTimespec(duration);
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

bool Runtime::IsOnOwnerThread() const noexcept {
    return !ring_->activated || ring_->owner_thread == std::this_thread::get_id();
}

void Runtime::ReleaseBuffer(SizeClass cls, std::uint32_t slot) noexcept {
    const std::size_t idx = ClassIndex(cls);
    assert(idx < k_num_classes);

    BufferSlots& s = buffer_slots_[idx];
    assert(slot < s.capacity && s.free_top < s.capacity);
    s.free[s.free_top++] = slot;
}

void Runtime::CheckFixed(const FixedBuffer& buf, unsigned len, unsigned buf_off) const noexcept {
    TINYIO_CHECK(buf.rt_ == this) << "FixedBuffer is empty or belongs to another Runtime";
    TINYIO_CHECK(buf_off <= ClassBytes(buf.cls_) && len <= ClassBytes(buf.cls_) - buf_off)
        << "buf_off + len exceeds FixedBuffer slot size";
}

bool Runtime::ArmWake() noexcept {
    if (ring_->wake_armed) {
        return true;
    }

    auto sqes = ReserveSqes<1>();
    if (!sqes) {
        return false;  // busy ring: stay awake and retry at the next tick
    }
    io_uring_sqe* sqe = (*sqes)[0];
    io_uring_prep_read(sqe, ring_->wake_fd, &ring_->wake_buf, sizeof(ring_->wake_buf), 0);
    io_uring_sqe_set_data(sqe, nullptr);
    ring_->wake_armed = true;
    return true;
}

void Runtime::ResumeReadyFibers(std::size_t max) noexcept {
    assert(current_ == nullptr);

    tick_budget_ = std::min(max, ready_.Size());
    while (tick_budget_ > 0 && !ready_.Empty()) {
        Fiber* f = ready_.PopFront();
        assert(f != nullptr);
        --tick_budget_;
        Resume(f);
    }
}

void Runtime::Yield() noexcept {
    TINYIO_CHECK(current_ != nullptr) << "Yield must only be called from a running fiber";
    // Fall back to the scheduler when ready_ is empty or the tick budget is
    // spent so SubmitRing()/ReapCqes() still run and I/O cannot starve.
    if (tick_budget_ > 0 && !ready_.Empty()) {
        Fiber* const from = current_;
        Fiber* const to = ready_.PopFront();
        assert(to != nullptr && to->rt == this && !to->done && to->pending_cqes == 0 &&
               to->next == nullptr);
        --tick_budget_;
        ready_.PushBack(from);
        current_ = to;
        SwitchContext(from->ctx, to->ctx);
        return;
    }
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
    // Direct Yield() switches may transfer control to another fiber before
    // returning to the scheduler, so recycle whichever fiber actually suspended.
    Fiber* const exited = std::exchange(current_, nullptr);
    assert(exited != nullptr && exited->rt == this);

    if (exited->done) {
        Recycle(exited);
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

void Runtime::EnqueueRemote(RemoteTask* task) noexcept {
    RemoteTask* old = inbox_.head.load(std::memory_order_relaxed);
    do {
        task->next = old;
    } while (!inbox_.head.compare_exchange_weak(old, task, std::memory_order_release,
                                                std::memory_order_relaxed));

    // Coalesce wakeups: only write eventfd when transitioning sleeping true -> false.
    // Dekker StoreLoad fence pairs with Run()'s seq_cst fence before re-checking head.
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (inbox_.sleeping.exchange(false, std::memory_order_acq_rel)) {
        ring_->Wake();
    }
}

void Runtime::DrainInbox(std::size_t max) noexcept {
    if (pending_remote_ == nullptr) {
        // Relaxed pre-check avoids a LOCK XCHG on every local-only tick.
        if (inbox_.head.load(std::memory_order_relaxed) == nullptr) {
            return;
        }
        RemoteTask* list = inbox_.head.exchange(nullptr, std::memory_order_acquire);
        if (list == nullptr) {
            return;
        }
        // Reverse LIFO stack into FIFO order.
        RemoteTask* prev = nullptr;
        while (list != nullptr) {
            RemoteTask* next = list->next;
            list->next = prev;
            prev = list;
            list = next;
        }
        pending_remote_ = prev;
    }

    // Run at most `max` tasks per tick so a remote flood cannot starve local
    // fibers, SubmitRing(), or ReapCqes(). Leave the remainder in FIFO order
    // and avoid touching inbox_.head again until pending_remote_ is drained.
    std::size_t budget = max;
    while (budget > 0 && pending_remote_ != nullptr) {
        RemoteTask* task = pending_remote_;
        pending_remote_ = task->next;
        --budget;
        task->run(*this, task);
    }
}

Result<void> Runtime::CallImpl(Runtime& dst, void (*invoke)(void*) noexcept, void* ctx) noexcept {
    TINYIO_CHECK(current_ != nullptr) << "Call() must only be called from a running fiber";
    TINYIO_CHECK(IsOnOwnerThread()) << "Call() must be called on this Runtime's thread";
    if (&dst == this) {
        invoke(ctx);
        return {};
    }

    struct CallFrame {
        struct Node : RemoteTask {
            CallFrame* frame = nullptr;
        };

        Node req{};
        Node reply{};
        void (*invoke)(void*) noexcept = nullptr;
        void* ctx = nullptr;
        Runtime* src_rt = nullptr;
        Fiber* caller = nullptr;
    };

    CallFrame frame{};
    frame.invoke = invoke;
    frame.ctx = ctx;
    frame.src_rt = this;
    frame.caller = current_;
    frame.req.frame = &frame;
    frame.req.run = [](Runtime&, RemoteTask* self) noexcept {
        auto* f = static_cast<CallFrame::Node*>(self)->frame;
        f->invoke(f->ctx);
        f->src_rt->EnqueueRemote(&f->reply);
    };
    frame.reply.frame = &frame;
    frame.reply.run = [](Runtime& rt, RemoteTask* self) noexcept {
        auto* f = static_cast<CallFrame::Node*>(self)->frame;
        assert(rt.in_flight_remote_ > 0);
        --rt.in_flight_remote_;
        rt.ready_.PushBack(f->caller);
    };

    ++in_flight_remote_;
    dst.EnqueueRemote(&frame.req);
    Suspend();
    return {};
}

bool Runtime::Post(std::move_only_function<void()> fn) noexcept {
    TINYIO_CHECK(fn) << "Cannot post an empty function";

    struct HeapTask : RemoteTask {
        std::move_only_function<void()> fn;
    };

    auto* task = new (std::nothrow) HeapTask{};
    if (task == nullptr) [[unlikely]] {
        return false;
    }
    task->fn = std::move(fn);
    task->run = [](Runtime&, RemoteTask* self) noexcept {
        auto* t = static_cast<HeapTask*>(self);
        t->fn();
        delete t;
    };
    EnqueueRemote(task);
    return true;
}

std::size_t Runtime::ReapCqes() noexcept {
    unsigned head = 0;
    io_uring_cqe* cqe = nullptr;
    unsigned reaped = 0;

    io_uring_for_each_cqe(&ring_->raw, head, cqe) {
        ++reaped;

        auto* waiter = static_cast<IoWaiter*>(io_uring_cqe_get_data(cqe));
        if (waiter == nullptr) {
            // Internal runtime wakeup (stop_token eventfd).
            ring_->wake_armed = false;
            continue;
        }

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

    io_uring_cq_advance(&ring_->raw, reaped);  // single release-store advances CQ head
    return reaped;
}

Result<void> Runtime::EnsureSqSpace(unsigned n) noexcept {
    assert(n > 0);
    if (n > ring_->raw.sq.ring_entries) [[unlikely]] {
        return Err(std::errc::invalid_argument);
    }
    if (io_uring_sq_space_left(&ring_->raw) >= n) [[likely]] {
        return {};
    }

    int rc = 0;
    for (int attempt = 0; attempt < 2; ++attempt) {
        do {
            rc = io_uring_submit(&ring_->raw);
        } while (rc == -EINTR);

        if (io_uring_sq_space_left(&ring_->raw) >= n) {
            return {};
        }
        ReapCqes();
    }

    return Errno(rc < 0 ? -rc : EBUSY);
}

}  // namespace tinyio
