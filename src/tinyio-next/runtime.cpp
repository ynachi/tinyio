#include "tinyio-next/runtime.hpp"

#include <algorithm>
#include <cassert>
#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <stop_token>
#include <system_error>

#include <liburing.h>
#include <liburing/io_uring.h>

#include "tinyio/check.hpp"

#include "tinyio-next/context.hpp"
#include "tinyio-next/fiber.hpp"
#include "tinyio-next/result.hpp"
#include "tinyio-next/uring.hpp"

namespace tinyio::next {

namespace {

int SubmitRing(io_uring& ring, bool blocking) noexcept {
    if (blocking) {
        return io_uring_submit_and_wait(&ring, 1);
    }
    int rc = 0;
    do {
        rc = io_uring_submit_and_get_events(&ring);
    } while (rc == -EINTR);
    return rc;
}

bool IsTransient(int rc) { return rc == -EINTR || rc == -EBUSY || rc == -EAGAIN; }

}  // namespace

Runtime::Runtime(UringID id, RuntimeConfig config)
    : stacks_(config.max_fibers, config.stack_size),
      fibers_(config.max_fibers),
      ring_(config.ring_cfg, id) {
    for (std::size_t i = 0; i < config.max_fibers; ++i) {
        fibers_[i].stack = stacks_[i];
        fibers_[i].rt = this;
        pool_.PushBack(&fibers_[i]);
    }
}

// What should happen if a fiber is still suspended here?
// TODO: ynachi - come back to this
Runtime::~Runtime() {
    TINYIO_CHECK(current_ == nullptr) << "Cannot destroy Runtime from inside a running fiber";
    TINYIO_CHECK(in_flight_io_ == 0) << "Runtime destroyed with in-flight I/O operations";
    TINYIO_CHECK(live_fibers_ == 0)
        << "Runtime destroyed while fibers are still alive (did you forget Run()?)";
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

    std::stop_callback on_stop(st, [this] { ring_.Wake(); });

    // TODO: ynachi - set CPU affinity and ring owner thread here if needed
    for (;;) {
        ResumeReadyFibers(k_max_resume_per_tick);

        // Read the stop token once so ther everything bellow agree
        const bool may_get_work = st.stop_possible() && !st.stop_requested();
        if (live_fibers_ == 0 && !may_get_work && !ring_.wake_armed) {
            break;
        }

        assert((live_fibers_ == 0 || !ready_.Empty() || in_flight_io_ > 0) &&
               "Deadlock: live fibers exist, but none are ready and no I/O is in flight");

        const auto nothing_todo = [this] {
            return ready_.Empty() && io_uring_cq_ready(&ring_.raw) == 0;
        };

        // Never sleep without a wake read in flight if stop can still arrive
        bool should_block = nothing_todo();
        if (should_block and may_get_work) {
            should_block = ArmWake() && nothing_todo();
        }
        const bool needs_submit = should_block || io_uring_sq_ready(&ring_.raw) > 0 ||
                                  in_flight_io_ > 0 || io_uring_cq_has_overflow(&ring_.raw);
        const int rc = needs_submit ? SubmitRing(ring_.raw, should_block) : 0;
        ReapCqes();

        TINYIO_CHECK(rc >= 0 || IsTransient(rc))
            << "io_uring submit failed " << ErrorMessage(static_cast<std::errc>(-rc));
    }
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

        auto* waiter = static_cast<IoWaiter*>(io_uring_cqe_get_data(cqe));
        if (waiter == nullptr) {
            // Internal runtime wakeup (stop_token eventfd).
            ring_.wake_armed = false;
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

}  // namespace tinyio::next
