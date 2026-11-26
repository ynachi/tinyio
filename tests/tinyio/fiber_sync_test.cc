#include "tinyio/runtime/fiber_sync.hpp"

#include <chrono>
#include <csignal>
#include <memory>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "tinyio/error.hpp"

using namespace tinyio;

// Common fixture: a fresh single-threaded IO context for each test.
class FiberSyncTest : public ::testing::Test {
protected:
    IoOptions opts_;
    IO io_{0, opts_};
};

// ── FiberLatch ──────────────────────────────────────────────────────────────

// N workers count down; one waiter unblocks only after all N have fired.
TEST_F(FiberSyncTest, LatchBasic) {
    int count = 0;

    (void)io_.Spawn([&count](IO& rt) noexcept {
        Latch latch(rt, 3);

        for (int i = 0; i < 3; ++i) {
            (void)rt.Spawn([&latch, &count](IO&) noexcept {
                count++;
                latch.CountDown();
            });
        }

        latch.Wait();
        EXPECT_EQ(count, 3);
    });

    io_.RunUntilDone();
    EXPECT_EQ(count, 3);
}

// wait() on an already-zero latch must return without suspending.
TEST_F(FiberSyncTest, LatchWaitReturnsImmediatelyWhenCountIsZero) {
    bool reached_after_wait = false;

    (void)io_.Spawn([&](IO& rt) noexcept {
        Latch latch(rt, 0);
        latch.Wait();
        reached_after_wait = true;
    });

    io_.RunUntilDone();
    EXPECT_TRUE(reached_after_wait);
}

// count_down(n) decrements by n in one call, crossing zero atomically.
TEST_F(FiberSyncTest, LatchCountDownByN) {
    bool reached = false;

    (void)io_.Spawn([&](IO& rt) noexcept {
        Latch latch(rt, 3);

        (void)rt.Spawn([&](IO&) noexcept { latch.CountDown(3); });

        latch.Wait();
        reached = true;
    });

    io_.RunUntilDone();
    EXPECT_TRUE(reached);
}

// All fibers blocked on wait() are woken simultaneously when count hits 0.
TEST_F(FiberSyncTest, LatchMultipleWaiters) {
    int waiters_done = 0;

    (void)io_.Spawn([&](IO& rt) noexcept {
        Latch gate(rt, 1);
        Latch done(rt, 3);

        for (int i = 0; i < 3; ++i) {
            (void)rt.Spawn([&](IO&) noexcept {
                gate.Wait();
                waiters_done++;
                done.CountDown();
            });
        }

        // Yield once per spawned child so each reaches gate.wait() and suspends
        // before we fire the gate.
        (void)rt.Yield();
        (void)rt.Yield();
        (void)rt.Yield();

        gate.CountDown();  // wakes all 3 simultaneously
        done.Wait();
        EXPECT_EQ(waiters_done, 3);
    });

    io_.RunUntilDone();
    EXPECT_EQ(waiters_done, 3);
}

// ── FiberSemaphore ──────────────────────────────────────────────────────────

// Semaphore limits concurrent active fibers to its initial count.
TEST_F(FiberSyncTest, SemaphoreBasic) {
    int active = 0;
    int max_active = 0;

    (void)io_.Spawn([&](IO& rt) noexcept {
        Semaphore sem(rt, 2);
        Latch done(rt, 5);

        for (int i = 0; i < 5; ++i) {
            (void)rt.Spawn([&](IO& inner) noexcept {
                sem.Acquire();

                active++;
                if (active > max_active) {
                    max_active = active;
                }

                (void)inner.Yield();

                active--;
                sem.Release();
                done.CountDown();
            });
        }

        done.Wait();
        EXPECT_LE(max_active, 2);
    });

    io_.RunUntilDone();
}

// try_acquire succeeds (and decrements count) when slots are available.
TEST_F(FiberSyncTest, SemaphoreTryAcquireSucceedsWhenAvailable) {
    bool acquired = false;

    (void)io_.Spawn([&](IO& rt) noexcept {
        Semaphore sem(rt, 1);
        acquired = sem.TryAcquire();
    });

    io_.RunUntilDone();
    EXPECT_TRUE(acquired);
}

// try_acquire returns false instead of blocking when count is 0.
TEST_F(FiberSyncTest, SemaphoreTryAcquireFailsWhenExhausted) {
    bool second = false;

    (void)io_.Spawn([&](IO& rt) noexcept {
        Semaphore sem(rt, 1);
        EXPECT_TRUE(sem.TryAcquire());  // drains the slot
        second = sem.TryAcquire();      // nothing left
    });

    io_.RunUntilDone();
    EXPECT_FALSE(second);
}

// Waiters are woken in FIFO order (the wait queue is a fair queue).
TEST_F(FiberSyncTest, SemaphoreWaitersWokenFifo) {
    std::vector<int> order;

    (void)io_.Spawn([&](IO& rt) noexcept {
        Semaphore sem(rt, 0);  // start exhausted so every acquire blocks
        Latch done(rt, 3);

        for (int i = 1; i <= 3; ++i) {
            (void)rt.Spawn([&, i](IO&) noexcept {
                sem.Acquire();
                order.push_back(i);
                done.CountDown();
            });
        }

        // Let all 3 reach acquire() and enqueue as waiters before releasing.
        (void)rt.Yield();
        (void)rt.Yield();
        (void)rt.Yield();

        sem.Release();
        sem.Release();
        sem.Release();
        done.Wait();
    });

    io_.RunUntilDone();
    EXPECT_EQ(order, (std::vector<int>{1, 2, 3}));
}

// ── FiberMutex ──────────────────────────────────────────────────────────────

// Mutex serialises access: each fiber sees a consistent shared value.
TEST_F(FiberSyncTest, MutexBasic) {
    int shared = 0;

    (void)io_.Spawn([&](IO& rt) noexcept {
        Mutex m(rt);
        Latch done(rt, 5);

        for (int i = 0; i < 5; ++i) {
            (void)rt.Spawn([&](IO& inner) noexcept {
                auto guard = m.ScopedLock();
                int local = shared;
                (void)inner.Yield();  // try to induce a race
                shared = local + 1;
                done.CountDown();
            });
        }

        done.Wait();
        EXPECT_EQ(shared, 5);
    });

    io_.RunUntilDone();
}

// try_lock succeeds and sets the held flag when the mutex is free.
TEST_F(FiberSyncTest, MutexTryLockSucceedsWhenFree) {
    bool locked = false;

    (void)io_.Spawn([&](IO& rt) noexcept {
        Mutex m(rt);
        locked = m.TryLock();
        if (locked) {
            m.Unlock();
        }
    });

    io_.RunUntilDone();
    EXPECT_TRUE(locked);
}

// try_lock returns false without blocking when the mutex is already held.
TEST_F(FiberSyncTest, MutexTryLockFailsWhenHeld) {
    bool second = false;

    (void)io_.Spawn([&](IO& rt) noexcept {
        Mutex m(rt);
        EXPECT_TRUE(m.TryLock());
        second = m.TryLock();  // already held
        m.Unlock();
    });

    io_.RunUntilDone();
    EXPECT_FALSE(second);
}

// The Guard returned by scoped_lock() unlocks the mutex when it goes out of scope.
TEST_F(FiberSyncTest, MutexScopedLockReleasesOnDestruct) {
    bool relocked = false;

    (void)io_.Spawn([&](IO& rt) noexcept {
        Mutex m(rt);
        {
            auto g = m.ScopedLock();
            EXPECT_FALSE(m.TryLock());  // held by g
        }  // g destructs → unlock()
        relocked = m.TryLock();  // now free again
        if (relocked) {
            m.Unlock();
        }
    });

    io_.RunUntilDone();
    EXPECT_TRUE(relocked);
}

// Ownership is transferred to waiters in FIFO order.
TEST_F(FiberSyncTest, MutexWaitersWokenFifo) {
    std::vector<int> order;

    (void)io_.Spawn([&](IO& rt) noexcept {
        Mutex m(rt);
        Latch done(rt, 3);

        m.Lock();  // outer fiber holds the lock

        for (int i = 1; i <= 3; ++i) {
            (void)rt.Spawn([&, i](IO&) noexcept {
                m.Lock();  // blocks — mutex is held by outer
                order.push_back(i);
                m.Unlock();
                done.CountDown();
            });
        }

        // Let all 3 fibers enqueue as waiters before we release.
        (void)rt.Yield();
        (void)rt.Yield();
        (void)rt.Yield();

        m.Unlock();  // transfers ownership to fiber 1
        done.Wait();
    });

    io_.RunUntilDone();
    EXPECT_EQ(order, (std::vector<int>{1, 2, 3}));
}

// ── Baton ───────────────────────────────────────────────────────────────────

// Wait() on an already-posted baton returns without parking.
TEST_F(FiberSyncTest, BatonWaitReturnsImmediatelyWhenPosted) {
    bool reached = false;

    (void)io_.Spawn([&](IO& rt) noexcept {
        Baton b(rt);
        b.Post();
        b.Wait();
        reached = true;
    });

    io_.RunUntilDone();
    EXPECT_TRUE(reached);
}

// Post() is idempotent, and Wait() stays harmless after the baton is posted.
TEST_F(FiberSyncTest, BatonPostIsIdempotent) {
    bool reached = false;

    (void)io_.Spawn([&](IO& rt) noexcept {
        Baton b(rt);
        b.Post();
        b.Post();  // Posting twice must not break anything.
        b.Wait();
        b.Wait();  // Repeated waits on Posted are allowed.
        reached = true;
    });

    io_.RunUntilDone();
    EXPECT_TRUE(reached);
}

// try_wait reflects the posted state and never suspends.
TEST_F(FiberSyncTest, BatonTryWaitTracksPostedState) {
    bool before = true;
    bool after = false;

    (void)io_.Spawn([&](IO& rt) noexcept {
        Baton b(rt);
        before = b.TryWait();
        b.Post();
        after = b.TryWait();
    });

    io_.RunUntilDone();
    EXPECT_FALSE(before);
    EXPECT_TRUE(after);
}

// Post() only queues the waiter: it runs when the poster yields, not before.
// This is lifetime rule 2 of the Baton contract — the poster may not touch
// the baton after Post(), and the waiter may destroy it as soon as it runs.
TEST_F(FiberSyncTest, BatonPostQueuesWaiterUntilPosterYields) {
    bool waited = false;

    (void)io_.Spawn([&](IO& rt) noexcept {
        Baton b(rt);

        (void)rt.Spawn([&](IO&) noexcept {
            b.Wait();
            waited = true;
        });

        (void)rt.Yield();  // child runs to Wait() and parks
        EXPECT_FALSE(waited);
        b.Post();  // queues the child; it must not run yet
        EXPECT_FALSE(waited);
        (void)rt.Yield();  // only now does the waiter run
        EXPECT_TRUE(waited);
    });

    io_.RunUntilDone();
    EXPECT_TRUE(waited);
}

// The re-check sleep pattern the HybridLog flusher uses: a fresh one-shot
// baton per sleep, published through a pointer the poster clears with
// std::exchange. A wake that lands while the flusher is "in WriteFixed()"
// (pointer null) is dropped — and must not be lost, because the producer
// advanced the predicate before waking.
TEST_F(FiberSyncTest, BatonRecheckPatternDropsNoWakeups) {
    int pending = 0;  // the predicate / sticky state
    int sleeps = 0;
    int flushes = 0;
    bool shutting_down = false;

    (void)io_.Spawn([&](IO& rt) noexcept {
        Baton* flusher_wake = nullptr;
        Latch writer_done(rt, 1);
        Latch flusher_done(rt, 1);

        auto wake_flusher = [&]() noexcept {
            if (flusher_wake != nullptr) {
                std::exchange(flusher_wake, nullptr)->Post();
            }
        };

        // The flusher loop: re-check the predicate, then publish a fresh
        // baton; drains one unit of pending work per "WriteFixed()".
        (void)rt.Spawn([&](IO& inner) noexcept {
            while (!shutting_down) {
                if (pending == 0) {        // (1) re-check FIRST
                    Baton wake(inner);     // (2) fresh, one-shot
                    flusher_wake = &wake;  // (3) publish
                    ++sleeps;
                    wake.Wait();
                    continue;  // loop back to the re-check
                }
                --pending;
                ++flushes;
                (void)inner.Yield();  // writers may wake us in this window
            }
            flusher_done.CountDown();
        });

        // A writer: advance the predicate, then wake — exactly the order the
        // contract requires, twice hitting the window where the flusher is
        // mid-flush and the wake is dropped.
        (void)rt.Spawn([&](IO& inner) noexcept {
            for (int i = 0; i < 3; ++i) {
                ++pending;
                wake_flusher();
                (void)inner.Yield();
            }
            writer_done.CountDown();
        });

        // The outer fiber owns every local above; it must not return while
        // either child can still touch them.
        writer_done.Wait();
        while (pending > 0) {
            (void)rt.Yield();
        }
        shutting_down = true;
        wake_flusher();  // same path a real Shutdown() takes
        flusher_done.Wait();

        EXPECT_EQ(flushes, 3);
        EXPECT_GE(sleeps, 2);  // first sleep + at least the shutdown sleep
    });

    io_.RunUntilDone();
    EXPECT_EQ(flushes, 3);
}

// ── TaskGroup<T> ────────────────────────────────────────────────────────────

// All tasks run and their return values are accessible via results() after wait().
TEST_F(FiberSyncTest, TaskGroupResultBasic) {
    (void)io_.Spawn([](IO& rt) noexcept {
        TaskGroup<int> group(rt, 3);

        group.Spawn([](IO&) noexcept -> Result<int> { return 10; });
        group.Spawn([](IO&) noexcept -> Result<int> { return 20; });
        group.Spawn([](IO&) noexcept -> Result<int> { return 30; });

        group.Wait();

        auto& r = group.Results();
        ASSERT_TRUE(r[0].has_value() && r[0]->has_value());
        EXPECT_EQ(r[0]->value(), 10);
        ASSERT_TRUE(r[1].has_value() && r[1]->has_value());
        EXPECT_EQ(r[1]->value(), 20);
        ASSERT_TRUE(r[2].has_value() && r[2]->has_value());
        EXPECT_EQ(r[2]->value(), 30);
    });

    io_.RunUntilDone();
}

// A task that returns an error populates its slot with that error.
TEST_F(FiberSyncTest, TaskGroupResultTaskError) {
    (void)io_.Spawn([](IO& rt) noexcept {
        TaskGroup<int> group(rt, 2);

        group.Spawn([](IO&) noexcept -> Result<int> { return 42; });
        group.Spawn(
            [](IO&) noexcept -> Result<int> { return Error::FailErrno(EINVAL, "test-op"); });

        group.Wait();

        auto& r = group.Results();
        ASSERT_TRUE(r[0].has_value() && r[0]->has_value());
        EXPECT_EQ(r[0]->value(), 42);

        ASSERT_TRUE(r[1].has_value() && !r[1]->has_value());
        EXPECT_EQ(r[1]->error().Value(), EINVAL);
    });

    io_.RunUntilDone();
}

// Slots that were never spawned remain std::nullopt.
TEST_F(FiberSyncTest, TaskGroupResultUnspawnedSlotIsNullopt) {
    (void)io_.Spawn([](IO& rt) noexcept {
        TaskGroup<int> group(rt, 3);

        group.Spawn([](IO&) noexcept -> Result<int> { return 1; });
        // slots 1 and 2 are never spawned

        group.Wait();

        auto& r = group.Results();
        EXPECT_TRUE(r[0].has_value());
        EXPECT_FALSE(r[1].has_value());  // nullopt
        EXPECT_FALSE(r[2].has_value());  // nullopt
    });

    io_.RunUntilDone();
}

// ── TaskGroup ───────────────────────────────────────────────────────────────

// wait() unblocks only after all spawned children have completed.
TEST_F(FiberSyncTest, TaskGroupBasic) {
    int count = 0;

    (void)io_.Spawn([&count](IO& rt) noexcept {
        TaskGroup group(rt);

        ASSERT_TRUE(group.Spawn([&count](IO&) noexcept { count += 1; }).has_value());
        ASSERT_TRUE(group.Spawn([&count](IO&) noexcept { count += 2; }).has_value());

        group.Wait();
        EXPECT_EQ(count, 3);
    });

    io_.RunUntilDone();
    EXPECT_EQ(count, 3);
}

TEST_F(FiberSyncTest, TaskGroupSpawnAcceptsMoveOnlyNonVoidFiberTask) {
    int observed = 0;

    (void)io_.Spawn([&observed](IO& rt) noexcept {
        TaskGroup group(rt);
        auto payload = std::make_unique<int>(77);
        ASSERT_TRUE(group
                        .Spawn([&observed, p = std::move(payload)](IO&) noexcept -> int {
                            observed = *p;
                            return observed;
                        })
                        .has_value());
        group.Wait();
    });

    io_.RunUntilDone();
    EXPECT_EQ(observed, 77);
}

// 3 sleeps done one-after-another (sequential) vs. 3 sleeps issued simultaneously
// via TaskGroup (concurrent). The concurrent case should finish in ~1× the sleep
// duration while the sequential case takes ~3×, demonstrating that TaskGroup
// overlaps I/O wait time across fibers.
TEST_F(FiberSyncTest, TaskGroupConcurrentSleepsFasterThanSequential) {
    using namespace std::chrono;
    constexpr nanoseconds sleep_dur = milliseconds(20);

    nanoseconds sequential_elapsed{};
    nanoseconds concurrent_elapsed{};

    // Sequential: each sleep must complete before the next one starts.
    (void)io_.Spawn([&, sleep_dur](IO& rt) noexcept {
        auto t0 = steady_clock::now();
        for (int i = 0; i < 3; ++i) {
            (void)rt.SleepForNs(sleep_dur);
        }
        sequential_elapsed = steady_clock::now() - t0;
    });
    io_.RunUntilDone();

    // Concurrent: all 3 sleeps are in flight simultaneously.
    (void)io_.Spawn([&, sleep_dur](IO& rt) noexcept {
        TaskGroup group(rt);
        const auto t0 = steady_clock::now();
        for (int i = 0; i < 3; ++i) {
            (void)group.Spawn(
                [sleep_dur](IO& inner) noexcept { (void)inner.SleepForNs(sleep_dur); });
        }
        group.Wait();
        concurrent_elapsed = steady_clock::now() - t0;
    });
    io_.RunUntilDone();

    // Sequential ≈ 3 × sleep_dur, concurrent ≈ 1 × sleep_dur.
    // Require concurrent < sequential / 2 to tolerate scheduler jitter.
    EXPECT_LT(concurrent_elapsed, sequential_elapsed / 2)
        << "sequential=" << duration_cast<milliseconds>(sequential_elapsed).count() << "ms"
        << "  concurrent=" << duration_cast<milliseconds>(concurrent_elapsed).count() << "ms";
}

// wait() with no tasks spawned must return immediately without suspending.
TEST_F(FiberSyncTest, TaskGroupWaitWithNoTasksReturnsImmediately) {
    bool reached = false;

    (void)io_.Spawn([&](IO& rt) noexcept {
        TaskGroup group(rt);
        group.Wait();
        reached = true;
    });

    io_.RunUntilDone();
    EXPECT_TRUE(reached);
}

// ── Death tests for release-active invariant checks ─────────────────────────

TEST(FiberSyncDeathTest, TaskGroupOverflowAborts) {
    EXPECT_EXIT(
        {
            IO io(0, IoOptions{});
            (void)io.Spawn([](IO& rt) noexcept {
                TaskGroup<int> group(rt, 1);
                (void)group.Spawn([](IO&) noexcept -> Result<int> { return 1; });
                (void)group.Spawn([](IO&) noexcept -> Result<int> { return 2; });
                group.Wait();
            });
            io.RunUntilDone();
        },
        ::testing::KilledBySignal(SIGABRT), "more spawns than capacity");
}

TEST(FiberSyncDeathTest, SyncWaitOutsideFiberAborts) {
    EXPECT_EXIT(
        {
            IO io(0, IoOptions{});
            Mutex mu(io);
            mu.Lock();
        },
        ::testing::KilledBySignal(SIGABRT), "outside a fiber");
    EXPECT_EXIT(
        {
            IO io(0, IoOptions{});
            Baton baton(io);
            baton.Wait();
        },
        ::testing::KilledBySignal(SIGABRT), "outside a fiber");
}

TEST(FiberSyncDeathTest, UnlockUnheldMutexAborts) {
    EXPECT_EXIT(
        {
            IO io(0, IoOptions{});
            Mutex mu(io);
            mu.Unlock();
        },
        ::testing::KilledBySignal(SIGABRT), "unlocked");
}

TEST(FiberSyncDeathTest, NegativeCountsAbort) {
    EXPECT_EXIT(
        {
            IO io(0, IoOptions{});
            Latch latch(io, -1);
        },
        ::testing::KilledBySignal(SIGABRT), "non-negative");
    EXPECT_EXIT(
        {
            IO io(0, IoOptions{});
            Semaphore sem(io, -1);
        },
        ::testing::KilledBySignal(SIGABRT), "non-negative");
}
