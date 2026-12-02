#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <utility>

#include "tinyio/detail/mpsc_queue.hpp"
#include "tinyio/logging.hpp"
#include "tinyio/runtime/runtime.hpp"

namespace tinyio {
bool IO::TickCounted(int& consecutive_errors, const char* who) noexcept {
    auto res = Tick();
    if (res) {
        consecutive_errors = 0;
        return true;
    }
    TINYIO_LOG(error, "{}: tick failed: [{}] {}", who, res.error().Context(),
               res.error().Message());
    return ++consecutive_errors < k_max_tick_errors;
}

//
// The event loop
//

Result<void> IO::Tick() noexcept {
    // resume -> submit/wait -> reap (kio's pipeline).
    //
    // Phase 1: harvest tasks posted from remote threads, then resume the
    // ready fibers. Resuming is what arms the SQEs, so doing it first means
    // the submit below carries them into the kernel in this very iteration.
    cached_now_ns_ = 0;
    DrainRemote();
    ResumeReadyFibers();

    // Quiesce check: phase 1 may just have finished the last fiber, and
    // blocking in submit_and_wait now would wait for a completion that can
    // never arrive. Live fibers do not count: one parked on a sync primitive
    // waits for no completion either.
    if (drain_to_completion_ && inflight_ops_ == 0 && ready_queue_.Empty() && !HasPendingPosts()) {
        return {};
    }

    if (!wake_armed_ && !stopping_.load(std::memory_order_relaxed)) {
        if (auto res = ArmWakeRead(); !res) {
            TINYIO_LOG(warn, "failed to arm eventfd read: [{}] {}", res.error().Context(),
                       res.error().Message());
        }
    }

    // Phase 2: submit, and sleep only when nothing is runnable.
    cached_now_ns_ = 0;
    auto submitted = SubmitOrWait();

    // Phase 3: reap, even when the submit failed: completions already in the
    // CQ still have to wake their fibers. They only mark fibers ready; the
    // next iteration's phase 1 resumes them.
    (void)DrainCompletions();

    // Cancel overdue timed ops. Runs after DrainCompletions() on purpose:
    // ops that completed in this batch have already been disarmed, so we
    // never cancel an op whose result the fiber is about to consume.
    ProcessExpiredTimers();

    return submitted;
}

void IO::DrainRemote() {
    if (!HasPendingPosts()) {
        return;
    }

    constexpr size_t k_max_bulk = 64;
    std::array<std::move_only_function<void(IO&) noexcept>, k_max_bulk> fns;

    // Bounded per tick, so a flood of posts cannot starve the I/O.
    size_t total = 0;
    while (total < opts_.batch_max_size) {
        const size_t dequeued = post_queue_->TryDequeueBulk(
            fns.data(), std::min(k_max_bulk, opts_.batch_max_size - total));
        if (dequeued == 0) {
            break;
        }
        post_state_.fetch_sub(dequeued, std::memory_order_acq_rel);

        for (size_t i = 0; i < dequeued; ++i) {
            if (auto res = Spawn(std::move(fns[i])); !res) {
                TINYIO_LOG(error, "failed to spawn posted task: [{}] {}", res.error().Context(),
                           res.error().Message());
            }
        }
        total += dequeued;
        if (!HasPendingPosts()) {
            break;
        }
    }
}

bool IO::EnqueuePost(std::move_only_function<void(IO&) noexcept> task) noexcept {
    // One CAS claims a pending-post slot and takes the sleeping bit. The owner
    // sets that bit with an RMW on this same atomic, so a CAS ordered after it
    // sees the bit here, and one ordered before it raises the count that the
    // owner re-checks before sleeping. Either way no wakeup is lost.
    uint64_t cur = post_state_.load(std::memory_order_relaxed);
    uint64_t next = 0;
    do {
        if ((cur & k_post_closed_bit) != 0) {
            return false;
        }
        next = (cur + 1) & ~k_sleeping_bit;
    } while (!post_state_.compare_exchange_weak(cur, next, std::memory_order_acq_rel,
                                                std::memory_order_relaxed));

    // Wake BEFORE publishing the task. Once Enqueue() publishes it, the owner
    // may run it, stop, drain and destroy this IO, so the publishing store must
    // be the last thing this thread touches here. Until then the raised count
    // keeps the owner from sleeping or finishing its drain: at worst it spins
    // a few ticks waiting for the push to land.
    if ((cur & k_sleeping_bit) != 0) {
        Wake();
    }
    if (!post_queue_->Enqueue(std::move(task))) {
        post_state_.fetch_sub(1, std::memory_order_acq_rel);
        return false;
    }
    return true;
}

void IO::ResumeReadyFibers() {
    for (size_t processed = 0; processed < opts_.batch_max_size; ++processed) {
        auto* fiber = PopReady();
        if (fiber == nullptr) {
            break;
        }

        detail::fiber::Fiber* next1 = nullptr;
        if (ready_queue_.Peek(0, next1)) {
            __builtin_prefetch(next1, 1, 3);
            __builtin_prefetch(next1->context.sp, 0, 3);
            detail::fiber::Fiber* next2 = nullptr;
            if (ready_queue_.Peek(1, next2)) {
                __builtin_prefetch(next2, 0, 3);
            }
        }

        ResumeFiber(fiber);

        if (fiber->state == detail::fiber::FiberState::done) {
            DestroyFiber(fiber);
        }
    }
}

Result<void> IO::SubmitOrWait() noexcept {
    // Always pass IORING_ENTER_GETEVENTS when DEFER_TASKRUN is enabled, even
    // when IORING_SETUP_TASKRUN_FLAG is also set: submitting a batch of SQEs on
    // a runnable tick already enters the kernel, and IORING_ENTER_GETEVENTS
    // flushes any task_work completions generated during ResumeReadyFibers()
    // or io_submit_sqes() in the same syscall instead of delaying them by a
    // full tick (which adds ~8-11% to HTTP p99 under saturation).
    const bool get_events = (opts_.additional_uring_flags & IORING_SETUP_DEFER_TASKRUN) != 0;

    // Only block when there is no local work to do.
    if (io_uring_cq_ready(&ring_) > 0 || !ready_queue_.Empty() || HasPendingPosts()) {
        if (const int ret = SubmitSqes(get_events); ret < 0) {
            return Error::FailErrno(-ret, "submit_or_wait.io_uring_submit");
        }
        return {};
    }

    // Announce sleep BEFORE re-checking pending posts and entering the kernel.
    // Any concurrent EnqueuePost() either increments the count before this
    // fetch_or (caught via `prev` below) or afterwards (its count CAS sees
    // k_sleeping_bit, clears it, and calls Wake() to write eventfd).
    const uint64_t prev = post_state_.fetch_or(k_sleeping_bit, std::memory_order_acq_rel);
    if ((prev & k_post_count_mask) != 0) {
        post_state_.fetch_and(~k_sleeping_bit, std::memory_order_relaxed);
        if (const int ret = SubmitSqes(get_events); ret < 0) {
            return Error::FailErrno(-ret, "submit_or_wait.io_uring_submit");
        }
        return {};
    }

    // Sleep until a CQE arrives, the eventfd is written, or the nearest
    // armed wheel deadline passes. The bound is a syscall argument
    // (IORING_ENTER_EXT_ARG) - no timeout SQE exists anywhere.
    __kernel_timespec ts{};
    __kernel_timespec* tsp = nullptr;
    if (timer_wheel_->HasArmed()) {
        if (const auto ns = timer_wheel_->NsUntilNext(NowNs()); ns.has_value()) {
            ts.tv_sec = static_cast<long long>(*ns / 1'000'000'000ULL);
            ts.tv_nsec = static_cast<long long>(*ns % 1'000'000'000ULL);
            tsp = &ts;
        }
    }

    io_uring_cqe* cqe = nullptr;
    const auto ret = io_uring_submit_and_wait_timeout(&ring_, &cqe, 1, tsp, nullptr);
    cached_now_ns_ = 0;

    if ((post_state_.load(std::memory_order_relaxed) & k_sleeping_bit) != 0) {
        post_state_.fetch_and(~k_sleeping_bit, std::memory_order_relaxed);
    }

    if (ret >= 0 || ret == -EINTR || ret == -ETIME) {
        return {};
    }
    // The same transient failures SubmitSqes() survives, and this is the
    // GETEVENTS path the man page names for EBUSY. Reap so the kernel can
    // flush its overflow, and let the next tick wait again.
    if (ret == -EBUSY || ret == -EAGAIN) {
        ReapOverflow();
        return {};
    }
    return Error::FailErrno(-ret, "submit_or_wait.io_uring_submit_and_wait_timeout");
}

int IO::SubmitSqes(const bool get_events) noexcept {
    // Two failures are transient and the requests stay queued:
    //
    //   -EINTR            the syscall was interrupted before it did anything.
    //   -EBUSY/-EAGAIN    the kernel could not flush the completion queue:
    //                      the CQ ring is full and the overflow list could not
    //                      be extended. The documented recovery is to reap the
    //                      completions and submit again.
    bool reaped = false;
    for (int attempt = 0; attempt < 4; ++attempt) {
        const int ret =
            get_events ? io_uring_submit_and_get_events(&ring_) : io_uring_submit(&ring_);
        if (ret >= 0) {
            return ret;
        }
        if (ret == -EINTR) {
            continue;
        }
        if ((ret == -EBUSY || ret == -EAGAIN) && !reaped) {
            reaped = true;
            ReapOverflow();
            continue;
        }
        return ret;
    }
    return -EAGAIN;
}

void IO::ReapOverflow() noexcept {
    // Flush the kernel-side overflow into the CQ, then reap it so the CQ head
    // advances and the kernel has room for the next completion. Reaping only
    // marks fibers ready, so it is safe inside a fiber's GetSqe() too.
    (void)io_uring_get_events(&ring_);
    (void)DrainCompletions();
}

std::size_t IO::DrainCompletions() noexcept {
    io_uring_cqe* cqe = nullptr;
    unsigned head = 0;
    unsigned count = 0;

    io_uring_for_each_cqe(&ring_, head, cqe) {
        ++count;
        const uint64_t data = io_uring_cqe_get_data64(cqe);

        if (data == k_wakeup_sentinel) {
            // Re-armed after cq_advance: no new SQE while the CQ is iterated.
            wake_armed_ = false;
            continue;
        }

        if (data == k_fiber_cancel_sentinel) {
            // Untracked fire-and-forget cancel CQE (IOSQE_CQE_SKIP_SUCCESS
            // suppresses successes; only failed cancels arrive here).
            continue;
        }

        --inflight_ops_;

        auto* fiber = op_registry_.Complete(data, cqe->res);
        TINYIO_CHECK(fiber->pending_ops > 0) << "CQE for fiber with zero pending_ops";
        if (--fiber->pending_ops == 0) {
            // The common case of a timed op beating its deadline. O(1) unlink.
            if (fiber->timer_armed) [[unlikely]] {
                timer_wheel_->Disarm(fiber);
            }
            PushReady(fiber);
        }
    }

    io_uring_cq_advance(&ring_, count);

    if (!wake_armed_ && !stopping_.load(std::memory_order_relaxed)) {
        if (auto res = ArmWakeRead(); !res) {
            TINYIO_LOG(warn, "failed to re-arm eventfd read: [{}] {}", res.error().Context(),
                       res.error().Message());
        }
    }

    return count;
}

Result<io_uring_sqe*> IO::GetSqe() noexcept {
    io_uring_sqe* sqe = io_uring_get_sqe(&ring_);
    if (sqe == nullptr) {
        // The SQ is full: submit what is queued so the kernel can consume the
        // entries. Reaping would not help here: it frees CQ space, not SQ slots.
        if (const int ret = SubmitSqes(false); ret < 0) {
            return Error::FailErrno(-ret, "get_sqe.submit");
        }
        sqe = io_uring_get_sqe(&ring_);
    }

    if (sqe == nullptr) {
        return Error::FailErrno(ENOSPC, "get_sqe");
    }
    return sqe;
}

void IO::ProcessExpiredTimers() noexcept {
    if (!timer_wheel_->HasArmed()) {
        return;
    }

    const uint64_t now_ns = NowNs();
    timer_wheel_->Expire(now_ns, [&](detail::fiber::Fiber* fiber) noexcept {
        // A prior GetSqe() in this pass may have reaped completions via
        // ReapOverflow(); skip fibers whose op(s) already completed.
        if (fiber->pending_ops == 0) {
            return;
        }
        for (std::uint32_t i = 0; i < fiber->active_token_count; ++i) {
            const detail::OpToken tok = fiber->active_tokens[i];
            if (!op_registry_.IsInFlight(tok)) {
                continue;
            }

            auto res = GetSqe();
            if (!res) {
                // Only re-arm if this fiber still has uncompleted ops (ReapOverflow()
                // inside GetSqe() may have finished it and queued it ready).
                if (fiber->pending_ops > 0) {
                    TINYIO_LOG(error, "timeout cancel SQE alloc failed: [{}] {}",
                               res.error().Context(), res.error().Message());
                    timer_wheel_->Arm(
                        fiber, detail::SaturatingAddNs(now_ns, detail::TimerWheel::k_tick_ns),
                        now_ns);
                }
                return;
            }

            if (!op_registry_.TryMarkCanceled(tok)) {
                // GetSqe() triggered ReapOverflow() and completed tok mid-call;
                // consume the acquired SQE with a skipped NOP filler.
                io_uring_prep_nop(res.value());
                res.value()->flags |= IOSQE_CQE_SKIP_SUCCESS;
                io_uring_sqe_set_data64(res.value(), k_fiber_cancel_sentinel);
                continue;
            }

            fiber->timed_out = true;
            io_uring_prep_cancel64(res.value(), tok, 0);
            res.value()->flags |= IOSQE_CQE_SKIP_SUCCESS;
            io_uring_sqe_set_data64(res.value(), k_fiber_cancel_sentinel);
        }
    });
}

//
// Cross-thread wakeup
//

void IO::Wake() noexcept {
    constexpr uint64_t one = 1;
    // wake_fd_ stays open until ~IO(). EnqueuePost() calls this before it
    // publishes its task, while its pending count still holds the owner in
    // the loop, and Run() destroys its stop_callback before returning.
    if (wake_fd_ < 0) {
        return;
    }
    // A non-blocking eventfd write never sleeps, so it cannot be interrupted.
    // EAGAIN means the counter is saturated, which already wakes the reader.
    if (::write(wake_fd_, &one, sizeof(one)) < 0 && errno != EAGAIN) {
        TINYIO_LOG(warn, "failed to wake io context with eventfd: {}", std::strerror(errno));
    }
}

Result<void> IO::ArmWakeRead() noexcept {
    // Claim the flag BEFORE GetSqe(): on a full SQ it submits, and a submit
    // that hits EBUSY reaps through DrainCompletions(), which re-arms whenever
    // the flag is clear. Setting it afterwards would let that nested call arm
    // a second eventfd read.
    wake_armed_ = true;
    auto sqe = GetSqe();
    if (!sqe) {
        wake_armed_ = false;
        return std::unexpected(std::move(sqe.error()));
    }
    io_uring_prep_read(*sqe, wake_fd_, &wake_value_, sizeof(wake_value_), 0);
    io_uring_sqe_set_data64(*sqe, k_wakeup_sentinel);
    return {};
}

}  // namespace tinyio
