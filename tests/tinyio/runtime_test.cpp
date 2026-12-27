#include "tinyio/runtime.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <latch>
#include <memory>
#include <stop_token>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

using namespace tinyio;

TEST(RuntimeTest, BasicRunToCompletion) {
    Runtime rt(UringID{0});
    int count = 0;
    bool ok = rt.Spawn([&] {
        for (int i = 0; i < 10; ++i) {
            ++count;
        }
    });
    rt.Run({});
    ASSERT_TRUE(ok);
    ASSERT_EQ(count, 10);
}

TEST(RuntimeTest, NestedSpawn) {
    Runtime rt(UringID{0}, {.max_fibers = 16});
    bool a_done = false;
    bool b_done = false;

    bool ok = rt.Spawn([&] {
        ASSERT_TRUE(rt.Spawn([&] { b_done = true; }));
        EXPECT_FALSE(b_done);
        a_done = true;
    });

    rt.Run({});
    ASSERT_TRUE(ok);
    EXPECT_TRUE(a_done);
    EXPECT_TRUE(b_done);
}

TEST(RuntimeTest, YieldFairnessFifo) {
    Runtime rt(UringID{0}, {.max_fibers = 16});
    std::vector<std::string_view> log;

    ASSERT_TRUE(rt.Spawn([&] {
        log.emplace_back("A1");
        rt.Yield();
        // The other fiber should be able to push B1 at that point
        log.emplace_back("A2");
    }));

    ASSERT_TRUE(rt.Spawn([&] {
        log.emplace_back("B1");
        rt.Yield();
        log.emplace_back("B2");
    }));

    rt.Run({});
    EXPECT_EQ(log, (std::vector<std::string_view>{"A1", "B1", "A2", "B2"}));
}

TEST(RuntimeTest, FibersExceedingTickBatchAllComplete) {
    // Exceeds k_max_resume_per_tick (256), spanning multiple Run() ticks.
    constexpr std::size_t k_fiber_count = 600;
    Runtime rt(UringID{0}, {.max_fibers = k_fiber_count});
    // Per-fiber progress: 0 = never ran, 1 = yielded without resuming, 2 = completed.
    std::vector<int> steps(k_fiber_count, 0);

    for (std::size_t i = 0; i < k_fiber_count; ++i) {
        ASSERT_TRUE(rt.Spawn([&rt, &steps, i] {
            ++steps[i];
            rt.Yield();
            ++steps[i];
        }));
    }

    rt.Run({});
    for (std::size_t i = 0; i < k_fiber_count; ++i) {
        EXPECT_EQ(steps[i], 2) << "fiber " << i;
    }
}

TEST(RuntimeTest, PoolExhaustionAndRecycling) {
    Runtime rt(UringID{0}, {.max_fibers = 4});

    int ran = 0;
    for (int i = 0; i < 4; ++i) {
        ASSERT_TRUE(rt.Spawn([&] { ++ran; }));
    }

    // 5th concurrent spawn fails and immediately destroys its callable.
    auto token = std::make_shared<int>(0);
    std::weak_ptr<int> weak = token;
    EXPECT_FALSE(rt.Spawn([t = std::move(token)] {
        (void)t;
        ADD_FAILURE() << "rejected fiber should never run";
    }));
    EXPECT_TRUE(weak.expired());

    rt.Run({});
    EXPECT_EQ(ran, 4);

    // After draining, the recycled slots handle 1,000 sequential fibers.
    for (int i = 0; i < 1000; ++i) {
        ASSERT_TRUE(rt.Spawn([&] { ++ran; }));
        rt.Run({});
    }
    EXPECT_EQ(ran, 1004);
}

TEST(RuntimeTest, RaiiCaptureRelease) {
    Runtime rt(UringID{0}, {.max_fibers = 4});

    auto shared = std::make_shared<int>(42);
    std::weak_ptr<int> weak = shared;

    bool guard_destroyed = false;
    std::unique_ptr<bool, void (*)(bool*)> guard(&guard_destroyed,
                                                 [](bool* flag) { *flag = true; });

    ASSERT_TRUE(rt.Spawn([s = std::move(shared), g = std::move(guard)] {
        EXPECT_EQ(*s, 42);
        EXPECT_FALSE(*g);
    }));
    // Captures stay alive while the fiber is queued.
    EXPECT_EQ(weak.use_count(), 1);
    EXPECT_FALSE(guard_destroyed);

    rt.Run({});

    // Captures must be released when the fiber finishes, before ~Runtime().
    EXPECT_EQ(weak.use_count(), 0);
    EXPECT_TRUE(guard_destroyed);
}

TEST(RuntimeDeathTest, SpawnEmptyFunctionAborts) {
    Runtime rt(UringID{0}, {.max_fibers = 4, .ring_cfg = {.sq_entries = 64}});
    EXPECT_DEATH((void)rt.Spawn({}), "Cannot spawn an empty function");
    EXPECT_DEATH((void)rt.Spawn(nullptr), "Cannot spawn an empty function");
}

TEST(RuntimeDeathTest, RunInsideFiberAborts) {
    EXPECT_DEATH(
        {
            Runtime rt(UringID{0}, {.max_fibers = 4, .ring_cfg = {.sq_entries = 64}});
            (void)rt.Spawn([&] { rt.Run({}); });
            rt.Run({});
        },
        "Cannot call Run\\(\\) from inside a running fiber");
}

TEST(RuntimeTest, StopTokenWakesIdleRun) {
    Runtime rt(UringID{0}, {.max_fibers = 4, .ring_cfg = {.sq_entries = 64}});
    std::stop_source ss;

    std::jthread stopper([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        ss.request_stop();
    });

    rt.Run(ss.get_token());
    EXPECT_TRUE(ss.stop_requested());
}

TEST(RuntimeTest, StopTokenAlreadyRequestedReturnsImmediately) {
    Runtime rt(UringID{0}, {.max_fibers = 4, .ring_cfg = {.sq_entries = 64}});
    std::stop_source ss;
    ss.request_stop();

    rt.Run(ss.get_token());
    EXPECT_TRUE(ss.stop_requested());
}

TEST(RuntimeTest, StopTokenDrainsLiveFibersBeforeExit) {
    Runtime rt(UringID{0}, {.max_fibers = 4, .ring_cfg = {.sq_entries = 64}});
    std::stop_source ss;
    int steps = 0;

    ASSERT_TRUE(rt.Spawn([&] {
        ++steps;
        ss.request_stop();
        rt.Yield();
        ++steps;
    }));

    rt.Run(ss.get_token());
    EXPECT_EQ(steps, 2);
}

TEST(RuntimeTest, StopTokenShutdownDrainsThousandsOfFibers) {
    constexpr std::size_t k_fiber_count = 4000;
    Runtime rt(UringID{0}, {.max_fibers = k_fiber_count, .ring_cfg = {.sq_entries = 256}});
    std::stop_source ss;
    std::stop_token st = ss.get_token();

    std::latch all_started(static_cast<std::ptrdiff_t>(k_fiber_count));
    std::vector<int> completed(k_fiber_count, 0);
    auto live_token = std::make_shared<int>(1);
    std::weak_ptr<int> weak_token = live_token;

    for (std::size_t i = 0; i < k_fiber_count; ++i) {
        ASSERT_TRUE(rt.Spawn([&rt, st, &all_started, &completed, i, hold = live_token] {
            (void)hold;
            all_started.count_down();
            while (!st.stop_requested()) {
                rt.Yield();
            }
            // Exercise draining across multiple ticks after stop is requested.
            rt.Yield();
            completed[i] = 1;
        }));
    }
    live_token.reset();
    ASSERT_EQ(weak_token.use_count(), static_cast<long>(k_fiber_count));

    std::jthread stopper([&] {
        all_started.wait();
        ss.request_stop();
    });

    rt.Run(st);

    EXPECT_TRUE(st.stop_requested());
    EXPECT_EQ(weak_token.use_count(), 0);
    for (std::size_t i = 0; i < k_fiber_count; ++i) {
        EXPECT_EQ(completed[i], 1) << "fiber " << i;
    }
}

TEST(RuntimeDeathTest, IoOutsideFiberAborts) {
    std::array<int, 2> p{-1, -1};
    ASSERT_EQ(::pipe2(p.data(), O_CLOEXEC), 0);
    UniqueFd rfd{p[0]};
    UniqueFd wfd{p[1]};

    Runtime rt(UringID{0}, {.max_fibers = 4,
                            .ring_cfg = {.sq_entries = 64},
                            .buffer_pools = BufferPoolConfig{}.Set(SizeClass::K4, 1)});
    auto buf = rt.GetBuffer(SizeClass::K4);
    ASSERT_TRUE(buf.has_value());
    EXPECT_DEATH((void)rt.Read(rfd, *buf, 4, 0), "I/O must only be called from a running fiber");
    EXPECT_DEATH((void)rt.Write(wfd, *buf, 4, 0), "I/O must only be called from a running fiber");
    EXPECT_DEATH((void)rt.Fsync(wfd), "I/O must only be called from a running fiber");
}

TEST(RuntimeTest, DroppedStopSourceWithArmedWakeExits) {
    std::array<int, 2> p{-1, -1};
    ASSERT_EQ(::pipe2(p.data(), O_CLOEXEC), 0);
    UniqueFd rfd{p[0]};
    UniqueFd wfd{p[1]};

    Runtime rt(UringID{0}, {.max_fibers = 4,
                            .ring_cfg = {.sq_entries = 64},
                            .buffer_pools = BufferPoolConfig{}.Set(SizeClass::K4, 1)});
    std::stop_source ss;
    std::stop_token st = ss.get_token();
    std::latch parked(1);
    char ch = '\0';

    ASSERT_TRUE(rt.Spawn([&] {
        auto buf = rt.GetBuffer(SizeClass::K4);
        ASSERT_TRUE(buf.has_value());
        parked.count_down();
        ASSERT_TRUE(rt.Read(rfd, *buf, 1, static_cast<std::uint64_t>(-1)).has_value());
        ch = static_cast<char>(*buf->Data());
    }));

    std::jthread writer([&parked, w = wfd.Get(), owned = std::move(ss)]() mutable {
        parked.wait();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));  // let Run() arm wake_fd
        {
            const auto drop = std::move(owned);  // ~stop_source() without request_stop()
        }
        ASSERT_EQ(::write(w, "x", 1), 1);
    });

    rt.Run(st);
    writer.join();
    EXPECT_EQ(ch, 'x');
}

TEST(RuntimeTest, CpuYieldAlongsideInFlightIo) {
    std::array<int, 2> p{-1, -1};
    ASSERT_EQ(::pipe2(p.data(), O_CLOEXEC), 0);
    UniqueFd rfd{p[0]};
    UniqueFd wfd{p[1]};

    Runtime rt(UringID{0}, {.max_fibers = 4,
                            .ring_cfg = {.sq_entries = 64},
                            .buffer_pools = BufferPoolConfig{}.Set(SizeClass::K4, 1)});
    std::latch parked(1);
    bool io_done = false;
    char ch = '\0';

    ASSERT_TRUE(rt.Spawn([&] {
        auto buf = rt.GetBuffer(SizeClass::K4);
        ASSERT_TRUE(buf.has_value());
        parked.count_down();
        ASSERT_TRUE(rt.Read(rfd, *buf, 1, static_cast<std::uint64_t>(-1)).has_value());
        ch = static_cast<char>(*buf->Data());
        io_done = true;
    }));
    ASSERT_TRUE(rt.Spawn([&] {
        while (!io_done) {
            rt.Yield();
        }
    }));

    std::jthread writer([&parked, w = wfd.Get()] {
        parked.wait();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        ASSERT_EQ(::write(w, "z", 1), 1);
    });

    rt.Run({});
    writer.join();
    EXPECT_EQ(ch, 'z');
}

TEST(RuntimeTest, StopTokenCancelsParkedAccept) {
    auto listener = TcpListen(*SocketAddress::V4(0, "127.0.0.1"));
    ASSERT_TRUE(listener.has_value());

    Runtime rt(UringID{0}, {.max_fibers = 4, .ring_cfg = {.sq_entries = 64}});
    std::stop_source ss;
    std::stop_token st = ss.get_token();
    std::latch accepting(1);
    Result<UniqueFd> accept_res = Err(std::errc::invalid_argument);

    ASSERT_TRUE(rt.Spawn([&] {
        accepting.count_down();
        accept_res = rt.Accept(*listener);
    }));

    std::jthread stopper([&] {
        accepting.wait();
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
        ss.request_stop();
    });

    rt.Run(st);
    EXPECT_FALSE(accept_res.has_value());
    EXPECT_EQ(accept_res.error(), std::errc::operation_canceled);
}

TEST(RuntimeTest, StopTokenCancelsSleepAndResetsForNextRun) {
    Runtime rt(UringID{0}, {.max_fibers = 4, .ring_cfg = {.sq_entries = 64}});
    std::stop_source ss;
    std::latch sleeping(1);
    Result<void> first_sleep{};
    Result<void> during_stop_sleep{};
    Result<void> during_stop_zero_sleep{};

    ASSERT_TRUE(rt.Spawn([&] {
        sleeping.count_down();
        first_sleep = rt.Sleep(std::chrono::seconds(10));
        during_stop_sleep = rt.Sleep(std::chrono::seconds(10));
        during_stop_zero_sleep = rt.Sleep(std::chrono::nanoseconds::zero());
    }));

    std::jthread stopper([&] {
        sleeping.wait();
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
        ss.request_stop();
    });

    rt.Run(ss.get_token());
    ASSERT_FALSE(first_sleep.has_value());
    EXPECT_EQ(first_sleep.error(), std::errc::operation_canceled);
    ASSERT_FALSE(during_stop_sleep.has_value());
    EXPECT_EQ(during_stop_sleep.error(), std::errc::operation_canceled);
    ASSERT_FALSE(during_stop_zero_sleep.has_value());
    EXPECT_EQ(during_stop_zero_sleep.error(), std::errc::operation_canceled);

    // Stopping state resets when Run() exits; normal Sleep(-ETIME) succeeds.
    Result<void> normal_sleep = Err(std::errc::invalid_argument);
    Result<void> zero_sleep = Err(std::errc::invalid_argument);
    ASSERT_TRUE(rt.Spawn([&] {
        zero_sleep = rt.Sleep(std::chrono::nanoseconds::zero());
        normal_sleep = rt.Sleep(std::chrono::milliseconds(5));
    }));
    rt.Run({});
    EXPECT_TRUE(zero_sleep.has_value());
    EXPECT_TRUE(normal_sleep.has_value());
}

TEST(RuntimeTest, SameTickIoAndStopCancelsUnsubmittedSqe) {
    std::array<int, 2> p{-1, -1};
    ASSERT_EQ(::pipe2(p.data(), O_CLOEXEC), 0);
    UniqueFd rfd{p[0]};
    UniqueFd wfd{p[1]};

    Runtime rt(UringID{0}, {.max_fibers = 4,
                            .ring_cfg = {.sq_entries = 64},
                            .buffer_pools = BufferPoolConfig{}.Set(SizeClass::K4, 1)});
    std::stop_source ss;
    Result<unsigned> read_res = 0U;

    // Fiber 1 queues a pipe Read SQE; Fiber 2 requests stop in the same tick
    // before Run() reaches SubmitRing().
    ASSERT_TRUE(rt.Spawn([&] {
        auto buf = rt.GetBuffer(SizeClass::K4);
        ASSERT_TRUE(buf.has_value());
        read_res = rt.Read(rfd, *buf, 1, static_cast<std::uint64_t>(-1));
    }));
    ASSERT_TRUE(rt.Spawn([&] { ss.request_stop(); }));

    rt.Run(ss.get_token());
    ASSERT_FALSE(read_res.has_value());
    EXPECT_EQ(read_res.error(), std::errc::operation_canceled);
}

TEST(RuntimeTest, StopTokenCancelsInFlightOpWithDeadline) {
    std::array<int, 2> p{-1, -1};
    ASSERT_EQ(::pipe2(p.data(), O_CLOEXEC), 0);
    UniqueFd rfd{p[0]};
    UniqueFd wfd{p[1]};

    Runtime rt(UringID{0}, {.max_fibers = 4,
                            .ring_cfg = {.sq_entries = 64},
                            .buffer_pools = BufferPoolConfig{}.Set(SizeClass::K4, 1)});
    std::stop_source ss;
    std::latch parked(1);
    Result<unsigned> read_res = 0U;

    ASSERT_TRUE(rt.Spawn([&] {
        auto buf = rt.GetBuffer(SizeClass::K4);
        ASSERT_TRUE(buf.has_value());
        parked.count_down();
        read_res = rt.Read(rfd, *buf, 1, static_cast<std::uint64_t>(-1), 0,
                           std::chrono::steady_clock::now() + std::chrono::seconds(10));
    }));

    std::jthread stopper([&] {
        parked.wait();
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
        ss.request_stop();
    });

    rt.Run(ss.get_token());
    ASSERT_FALSE(read_res.has_value());
    EXPECT_EQ(read_res.error(), std::errc::operation_canceled);
}

TEST(RuntimeTest, PerOpDeadlineTimeoutAndCompletionBeforeExpiry) {
    std::array<int, 2> p{-1, -1};
    ASSERT_EQ(::pipe2(p.data(), O_CLOEXEC), 0);
    UniqueFd rfd{p[0]};
    UniqueFd wfd{p[1]};

    Runtime rt(UringID{0}, {.max_fibers = 4,
                            .ring_cfg = {.sq_entries = 64},
                            .buffer_pools = BufferPoolConfig{}.Set(SizeClass::K4, 1)});
    std::latch ready_for_write(1);
    char got = '\0';

    ASSERT_TRUE(rt.Spawn([&] {
        auto buf = rt.GetBuffer(SizeClass::K4);
        ASSERT_TRUE(buf.has_value());

        // 1. Future deadline expires -> timed_out.
        auto r1 = rt.Read(rfd, *buf, 1, static_cast<std::uint64_t>(-1), 0,
                          std::chrono::steady_clock::now() + std::chrono::milliseconds(15));
        ASSERT_FALSE(r1.has_value());
        EXPECT_EQ(r1.error(), std::errc::timed_out);

        // 2. Past and epoch-zero deadlines clamp cleanly -> timed_out (never EINVAL).
        auto r2 = rt.Read(rfd, *buf, 1, static_cast<std::uint64_t>(-1), 0,
                          std::chrono::steady_clock::now() - std::chrono::milliseconds(10));
        ASSERT_FALSE(r2.has_value());
        EXPECT_EQ(r2.error(), std::errc::timed_out);

        auto r3 = rt.Read(rfd, *buf, 1, static_cast<std::uint64_t>(-1), 0,
                          std::chrono::steady_clock::time_point{});
        ASSERT_FALSE(r3.has_value());
        EXPECT_EQ(r3.error(), std::errc::timed_out);

        // 3. Data arrives before deadline -> succeeds and cancels linked timeout.
        ready_for_write.count_down();
        auto r4 = rt.Read(rfd, *buf, 1, static_cast<std::uint64_t>(-1), 0,
                          std::chrono::steady_clock::now() + std::chrono::seconds(5));
        ASSERT_TRUE(r4.has_value());
        EXPECT_EQ(*r4, 1U);
        got = static_cast<char>(*buf->Data());
    }));

    std::jthread writer([&ready_for_write, w = wfd.Get()] {
        ready_for_write.wait();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        ASSERT_EQ(::write(w, "k", 1), 1);
    });

    rt.Run({});
    writer.join();
    EXPECT_EQ(got, 'k');
}
