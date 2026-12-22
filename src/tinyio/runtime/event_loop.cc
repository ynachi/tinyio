#include <algorithm>
#include <array>
#include <cassert>
#include <cerrno>
#include <cstring>
#include <utility>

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
    DrainRemote();
    ResumeReadyFibers();

    // Quiesce check during shutdown drain: phase 1 may just have finished the
    // last fiber, and blocking in submit_and_wait now would wait for a
    // completion that can never arrive. Live fibers do not count: one parked on
    // a sync primitive waits for no completion either.
    if (stopping_.load(std::memory_order_relaxed) && IsQuiesced()) {
        return {};
    }

    // Phase 2: submit, and sleep only when nothing is runnable.
    auto submitted = SubmitOrWait();

    // Phase 3: reap, even when the submit failed: completions already in the
    // CQ still have to wake their fibers. They only mark fibers ready; the
    // next iteration's phase 1 resumes them.
    (void)DrainCompletions();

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
        const size_t dequeued = post_queue_.TryDequeueBulk(
            fns.data(), std::min(k_max_bulk, opts_.batch_max_size - total));
        if (dequeued == 0) {
            break;
        }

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
    if (stopping_.load(std::memory_order_acquire)) {
        return false;
    }
    if (!post_queue_.Enqueue(std::move(task))) {
        return false;
    }
    if (sleeping_.load(std::memory_order_seq_cst) &&
        sleeping_.exchange(false, std::memory_order_seq_cst)) {
        Wake();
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
    // Only block when there is no local work to do. Checking cq_ready here is
    // a fast-path optimization: when completions are already sitting in the CQ,
    // we skip ArmWakeRead() and the seq_cst sleeping_ store (avoiding a
    // possible spurious Wake() from a concurrent Post()).
    //
    // On the non-blocking path, always pass IORING_ENTER_GETEVENTS when
    // defer_taskrun_ is set (even with IORING_SETUP_TASKRUN_FLAG): submitting
    // SQEs already enters the kernel, and GETEVENTS flushes task_work
    // completions generated during ResumeReadyFibers() / io_submit_sqes() in
    // the same syscall instead of delaying them by a full tick (~8-11% HTTP
    // p99 regression under saturation).
    if (io_uring_cq_ready(&ring_) > 0 || !ready_queue_.Empty() || HasPendingPosts()) {
        if (const int ret = SubmitSqes(defer_taskrun_); ret < 0) {
            return Error::FailErrno(-ret, "submit_or_wait.io_uring_submit");
        }
        return {};
    }

    // Arm the eventfd wake-read right before entering a blocking wait (unless
    // already armed or stopping). Because eventfd is stateful, a Wake() that
    // ran before this SQE is submitted leaves the counter non-zero and
    // completes the read immediately.
    if (!wake_armed_ && !stopping_.load(std::memory_order_relaxed)) {
        if (auto res = ArmWakeRead(); !res) {
            TINYIO_LOG(warn, "failed to arm eventfd read: [{}] {}", res.error().Context(),
                       res.error().Message());
            return std::unexpected(std::move(res.error()));
        }
    }

    // Announce sleep BEFORE re-checking pending posts and entering the kernel.
    // Dekker seq_cst ordering with EnqueuePost() (MpscQueue::Enqueue's seq_cst
    // CAS -> sleeping_.load(seq_cst)) guarantees either HasPendingPosts() sees
    // the enqueued item here or EnqueuePost() sees sleeping_ == true and calls
    // Wake(). Also re-check ready_queue_ in case ArmWakeRead()'s GetSqe()
    // flushed an overflow and woke a fiber.
    sleeping_.store(true, std::memory_order_seq_cst);
    if (!ready_queue_.Empty() || HasPendingPosts()) {
        sleeping_.store(false, std::memory_order_relaxed);
        if (const int ret = SubmitSqes(defer_taskrun_); ret < 0) {
            return Error::FailErrno(-ret, "submit_or_wait.io_uring_submit");
        }
        return {};
    }

    // Sleep until a CQE arrives or the eventfd is written.
    const int ret = io_uring_submit_and_wait(&ring_, 1);
    sleeping_.store(false, std::memory_order_relaxed);

    if (ret >= 0 || ret == -EINTR) {
        return {};
    }
    // The same transient failures SubmitSqes() survives, and this is the
    // GETEVENTS path the man page names for EBUSY. Reap so the kernel can
    // flush its overflow, and let the next tick wait again.
    if (ret == -EBUSY || ret == -EAGAIN) {
        ReapOverflow();
        return {};
    }
    return Error::FailErrno(-ret, "submit_or_wait.io_uring_submit_and_wait");
}

int IO::SubmitSqes(const bool get_events) noexcept {
    // Two failures are transient and the requests stay queued:
    //
    //   -EINTR            the syscall was interrupted before it did anything.
    //   -EBUSY/-EAGAIN    the kernel could not flush the completion queue:
    //                      the CQ ring is full and the overflow list could not
    //                      be extended. The documented recovery is to reap the
    //                      completions and submit again.
    // At most one overflow reap happens (guarded by `reaped`), so 2 attempts
    // cover normal submit + reap-and-retry; extra attempts absorb consecutive
    // EINTRs from signals.
    constexpr int k_max_submit_attempts = 4;
    bool reaped = false;
    for (int attempt = 0; attempt < k_max_submit_attempts; ++attempt) {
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
        assert(fiber->state == detail::fiber::FiberState::waiting &&
               fiber->wait_kind == detail::fiber::WaitKind::io);
        PushReady(fiber);
    }

    io_uring_cq_advance(&ring_, count);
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

//
// Cross-thread wakeup
//

void IO::Wake() noexcept {
    constexpr uint64_t one = 1;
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
    auto sqe = GetSqe();
    if (!sqe) {
        return std::unexpected(std::move(sqe.error()));
    }
    wake_armed_ = true;
    io_uring_prep_read(*sqe, wake_fd_, &wake_value_, sizeof(wake_value_), 0);
    io_uring_sqe_set_data64(*sqe, k_wakeup_sentinel);
    return {};
}

}  // namespace tinyio
