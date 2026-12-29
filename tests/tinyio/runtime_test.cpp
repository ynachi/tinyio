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
    Runtime rt;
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
    Runtime rt({.max_fibers = 16});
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
    Runtime rt({.max_fibers = 16});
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
    Runtime rt({.max_fibers = k_fiber_count});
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
    Runtime rt({.max_fibers = 4});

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
    Runtime rt({.max_fibers = 4});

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
    Runtime rt({.max_fibers = 4, .ring_cfg = {.sq_entries = 64}});
    EXPECT_DEATH((void)rt.Spawn({}), "Cannot spawn an empty function");
    EXPECT_DEATH((void)rt.Spawn(nullptr), "Cannot spawn an empty function");
}

TEST(RuntimeDeathTest, RunInsideFiberAborts) {
    EXPECT_DEATH(
        {
            Runtime rt({.max_fibers = 4, .ring_cfg = {.sq_entries = 64}});
            (void)rt.Spawn([&] { rt.Run({}); });
            rt.Run({});
        },
        "Cannot call Run\\(\\) from inside a running fiber");
}

TEST(RuntimeTest, StopTokenWakesIdleRun) {
    Runtime rt({.max_fibers = 4, .ring_cfg = {.sq_entries = 64}});
    std::stop_source ss;

    std::jthread stopper([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        ss.request_stop();
    });

    rt.Run(ss.get_token());
    EXPECT_TRUE(ss.stop_requested());
}

TEST(RuntimeTest, StopTokenAlreadyRequestedReturnsImmediately) {
    Runtime rt({.max_fibers = 4, .ring_cfg = {.sq_entries = 64}});
    std::stop_source ss;
    ss.request_stop();

    rt.Run(ss.get_token());
    EXPECT_TRUE(ss.stop_requested());
}

TEST(RuntimeTest, StopTokenDrainsLiveFibersBeforeExit) {
    Runtime rt({.max_fibers = 4, .ring_cfg = {.sq_entries = 64}});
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
    Runtime rt({.max_fibers = k_fiber_count, .ring_cfg = {.sq_entries = 256}});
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

    Runtime rt({.max_fibers = 4,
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

    Runtime rt({.max_fibers = 4,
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

    Runtime rt({.max_fibers = 4,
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

TEST(RuntimeTest, SleepZeroAndPositiveDurationComplete) {
    Runtime rt({.max_fibers = 4, .ring_cfg = {.sq_entries = 64}});
    Result<void> zero_sleep = Err(std::errc::invalid_argument);
    Result<void> normal_sleep = Err(std::errc::invalid_argument);
    ASSERT_TRUE(rt.Spawn([&] {
        zero_sleep = rt.Sleep(std::chrono::nanoseconds::zero());
        normal_sleep = rt.Sleep(std::chrono::milliseconds(5));
    }));
    rt.Run({});
    EXPECT_TRUE(zero_sleep.has_value());
    EXPECT_TRUE(normal_sleep.has_value());
}

TEST(RuntimeTest, StopTokenDrainsInFlightAndCleanupIo) {
    std::array<int, 2> p{-1, -1};
    ASSERT_EQ(::pipe2(p.data(), O_CLOEXEC), 0);
    UniqueFd rfd{p[0]};
    UniqueFd wfd{p[1]};

    Runtime rt({.max_fibers = 4,
                .ring_cfg = {.sq_entries = 64},
                .buffer_pools = BufferPoolConfig{}.Set(SizeClass::K4, 1)});
    std::stop_source ss;

    std::latch parked(1);
    char got = '\0';
    Result<void> close_res = Err(std::errc::invalid_argument);

    ASSERT_TRUE(rt.Spawn([&] {
        auto buf = rt.GetBuffer(SizeClass::K4);
        ASSERT_TRUE(buf.has_value());
        parked.count_down();
        // In-flight Read completes normally even after stop is requested.
        auto r = rt.Read(rfd, *buf, 1, static_cast<std::uint64_t>(-1));
        ASSERT_TRUE(r.has_value());
        EXPECT_EQ(*r, 1U);
        got = static_cast<char>(*buf->Data());
        // Post-stop cleanup I/O (e.g. Close) still executes through io_uring.
        close_res = rt.Close(std::move(rfd));
    }));

    std::jthread driver([&parked, &ss, w = wfd.Get()] {
        parked.wait();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        ss.request_stop();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        ASSERT_EQ(::write(w, "d", 1), 1);
    });

    rt.Run(ss.get_token());
    driver.join();
    EXPECT_EQ(got, 'd');
    EXPECT_TRUE(close_res.has_value());
}

TEST(RuntimeTest, PerOpTimeoutAndCompletionBeforeExpiry) {
    std::array<int, 2> p{-1, -1};
    ASSERT_EQ(::pipe2(p.data(), O_CLOEXEC), 0);
    UniqueFd rfd{p[0]};
    UniqueFd wfd{p[1]};

    Runtime rt({.max_fibers = 4,
                .ring_cfg = {.sq_entries = 64},
                .buffer_pools = BufferPoolConfig{}.Set(SizeClass::K4, 1)});
    std::latch ready_for_write(1);
    char got = '\0';

    ASSERT_TRUE(rt.Spawn([&] {
        auto buf = rt.GetBuffer(SizeClass::K4);
        ASSERT_TRUE(buf.has_value());

        // 1. Timeout expires -> timed_out.
        auto r1 =
            rt.Read(rfd, *buf, 1, static_cast<std::uint64_t>(-1), 0, std::chrono::milliseconds(15));
        ASSERT_FALSE(r1.has_value());
        EXPECT_EQ(r1.error(), std::errc::timed_out);

        // 2. Negative and zero timeouts expire at once -> timed_out (never EINVAL).
        auto r2 = rt.Read(rfd, *buf, 1, static_cast<std::uint64_t>(-1), 0,
                          -std::chrono::milliseconds(10));
        ASSERT_FALSE(r2.has_value());
        EXPECT_EQ(r2.error(), std::errc::timed_out);

        auto r3 = rt.Read(rfd, *buf, 1, static_cast<std::uint64_t>(-1), 0,
                          std::chrono::nanoseconds::zero());
        ASSERT_FALSE(r3.has_value());
        EXPECT_EQ(r3.error(), std::errc::timed_out);

        // 3. Data arrives before the timeout -> succeeds and cancels linked timeout.
        ready_for_write.count_down();
        auto r4 = rt.Read(rfd, *buf, 1, static_cast<std::uint64_t>(-1), 0, std::chrono::seconds(5));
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

TEST(RuntimeTest, WaitForStopReturnsImmediatelyWhenEmptyOrStopped) {
    Runtime rt({.max_fibers = 4, .ring_cfg = {.sq_entries = 64}});
    bool empty_res = true;
    ASSERT_TRUE(rt.Spawn([&] { empty_res = rt.WaitForStop(); }));
    rt.Run({});
    EXPECT_FALSE(empty_res);

    std::stop_source ss;
    ss.request_stop();
    bool stopped_res = false;
    ASSERT_TRUE(rt.Spawn([&] { stopped_res = rt.WaitForStop(); }));
    rt.Run(ss.get_token());
    EXPECT_TRUE(stopped_res);
}

TEST(RuntimeTest, WaitForStopWakesWithoutInFlightIo) {
    Runtime rt({.max_fibers = 4, .ring_cfg = {.sq_entries = 64}});
    std::stop_source ss;
    std::latch started(1);
    bool stopped = false;

    ASSERT_TRUE(rt.Spawn([&] {
        started.count_down();
        stopped = rt.WaitForStop();
    }));

    std::jthread stopper([&] {
        started.wait();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        ss.request_stop();
    });

    rt.Run(ss.get_token());
    EXPECT_TRUE(stopped);
}

TEST(RuntimeTest, CancelAllWithNoInFlightIoReturnsZero) {
    Runtime rt({.max_fibers = 4, .ring_cfg = {.sq_entries = 64}});
    Result<unsigned> res = Err(std::errc::invalid_argument);
    ASSERT_TRUE(rt.Spawn([&] { res = rt.CancelAll(); }));
    rt.Run({});
    ASSERT_TRUE(res.has_value());
    EXPECT_EQ(*res, 0U);
}

TEST(RuntimeTest, CancelFdWithNoInFlightIoReturnsZero) {
    std::array<int, 2> p{-1, -1};
    ASSERT_EQ(::pipe2(p.data(), O_CLOEXEC), 0);
    UniqueFd rfd{p[0]};
    UniqueFd wfd{p[1]};

    Runtime rt({.max_fibers = 4, .ring_cfg = {.sq_entries = 64}});
    Result<unsigned> res = Err(std::errc::invalid_argument);
    ASSERT_TRUE(rt.Spawn([&] { res = rt.Cancel(rfd); }));
    rt.Run({});
    ASSERT_TRUE(res.has_value());
    EXPECT_EQ(*res, 0U);
}

TEST(RuntimeTest, CancelFdUnblocksTargetFdWhileOtherInFlightIoCompletes) {
    auto addr = SocketAddress::V4(0, "127.0.0.1");
    ASSERT_TRUE(addr.has_value());
    auto listener = TcpListen(*addr, 16, false);
    ASSERT_TRUE(listener.has_value());

    std::array<int, 2> p{-1, -1};
    ASSERT_EQ(::pipe2(p.data(), O_CLOEXEC), 0);
    UniqueFd rfd{p[0]};
    UniqueFd wfd{p[1]};

    Runtime rt({.max_fibers = 8,
                .ring_cfg = {.sq_entries = 64},
                .buffer_pools = BufferPoolConfig{}.Set(SizeClass::K4, 1)});
    std::stop_source ss;
    std::latch parked(2);
    Result<UniqueFd> accept_res = Err(std::errc::invalid_argument);
    Result<unsigned> read_res = Err(std::errc::invalid_argument);
    Result<unsigned> cancel_res = Err(std::errc::invalid_argument);
    char ch = '\0';

    ASSERT_TRUE(rt.Spawn([&] {
        if (rt.WaitForStop()) {
            cancel_res = rt.Cancel(*listener);
        }
    }));
    ASSERT_TRUE(rt.Spawn([&] {
        parked.count_down();
        accept_res = rt.Accept(*listener);
    }));
    ASSERT_TRUE(rt.Spawn([&] {
        auto buf = rt.GetBuffer(SizeClass::K4);
        ASSERT_TRUE(buf.has_value());
        parked.count_down();
        read_res = rt.Read(rfd, *buf, 1, static_cast<std::uint64_t>(-1));
        if (read_res && *read_res == 1U) {
            ch = static_cast<char>(*buf->Data());
        }
    }));

    std::jthread driver([&parked, &ss, w = wfd.Get()] {
        parked.wait();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        ss.request_stop();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        ASSERT_EQ(::write(w, "m", 1), 1);
    });

    rt.Run(ss.get_token());
    driver.join();

    ASSERT_TRUE(cancel_res.has_value());
    EXPECT_EQ(*cancel_res, 1U);
    ASSERT_FALSE(accept_res.has_value());
    EXPECT_EQ(accept_res.error(), std::errc::operation_canceled);
    ASSERT_TRUE(read_res.has_value());
    EXPECT_EQ(*read_res, 1U);
    EXPECT_EQ(ch, 'm');
}

TEST(RuntimeTest, CancelFdReportsCanceledForTimedOp) {
    std::array<int, 2> p{-1, -1};
    ASSERT_EQ(::pipe2(p.data(), O_CLOEXEC), 0);
    UniqueFd rfd{p[0]};
    UniqueFd wfd{p[1]};

    Runtime rt({.max_fibers = 4,
                .ring_cfg = {.sq_entries = 64},
                .buffer_pools = BufferPoolConfig{}.Set(SizeClass::K4, 1)});
    std::stop_source ss;
    std::latch parked(1);
    Result<unsigned> read_res = Err(std::errc::invalid_argument);

    ASSERT_TRUE(rt.Spawn([&] {
        if (rt.WaitForStop()) {
            (void)rt.Cancel(rfd);
        }
    }));
    ASSERT_TRUE(rt.Spawn([&] {
        auto buf = rt.GetBuffer(SizeClass::K4);
        ASSERT_TRUE(buf.has_value());
        parked.count_down();
        read_res =
            rt.Read(rfd, *buf, 1, static_cast<std::uint64_t>(-1), 0, std::chrono::seconds(30));
    }));

    std::jthread stopper([&] {
        parked.wait();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        ss.request_stop();
    });

    rt.Run(ss.get_token());

    ASSERT_FALSE(read_res.has_value());
    EXPECT_EQ(read_res.error(), std::errc::operation_canceled);
}

TEST(RuntimeTest, WaitForStopAndCancelAllUnblocksParkedAcceptAndRead) {
    auto addr = SocketAddress::V4(0, "127.0.0.1");
    ASSERT_TRUE(addr.has_value());
    auto listener = TcpListen(*addr, 16, false);
    ASSERT_TRUE(listener.has_value());

    std::array<int, 2> p{-1, -1};
    ASSERT_EQ(::pipe2(p.data(), O_CLOEXEC), 0);
    UniqueFd rfd{p[0]};
    UniqueFd wfd{p[1]};

    Runtime rt({.max_fibers = 8,
                .ring_cfg = {.sq_entries = 64},
                .buffer_pools = BufferPoolConfig{}.Set(SizeClass::K4, 1)});
    std::stop_source ss;
    std::latch parked(2);
    Result<UniqueFd> accept_res = Err(std::errc::invalid_argument);
    Result<unsigned> read_res = Err(std::errc::invalid_argument);
    Result<unsigned> cancel_res = Err(std::errc::invalid_argument);

    ASSERT_TRUE(rt.Spawn([&] {
        if (rt.WaitForStop()) {
            cancel_res = rt.CancelAll();
        }
    }));
    ASSERT_TRUE(rt.Spawn([&] {
        parked.count_down();
        accept_res = rt.Accept(*listener);
    }));
    ASSERT_TRUE(rt.Spawn([&] {
        auto buf = rt.GetBuffer(SizeClass::K4);
        ASSERT_TRUE(buf.has_value());
        parked.count_down();
        read_res = rt.Read(rfd, *buf, 1, static_cast<std::uint64_t>(-1));
    }));

    std::jthread stopper([&] {
        parked.wait();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        ss.request_stop();
    });

    rt.Run(ss.get_token());

    ASSERT_TRUE(cancel_res.has_value());
    EXPECT_GE(*cancel_res, 2U);
    ASSERT_FALSE(accept_res.has_value());
    EXPECT_EQ(accept_res.error(), std::errc::operation_canceled);
    ASSERT_FALSE(read_res.has_value());
    EXPECT_EQ(read_res.error(), std::errc::operation_canceled);
}

TEST(RuntimeTest, CancelAllReportsCanceledForTimedOp) {
    std::array<int, 2> p{-1, -1};
    ASSERT_EQ(::pipe2(p.data(), O_CLOEXEC), 0);
    UniqueFd rfd{p[0]};
    UniqueFd wfd{p[1]};

    Runtime rt({.max_fibers = 4,
                .ring_cfg = {.sq_entries = 64},
                .buffer_pools = BufferPoolConfig{}.Set(SizeClass::K4, 1)});
    std::stop_source ss;
    std::latch parked(1);
    Result<unsigned> read_res = Err(std::errc::invalid_argument);

    ASSERT_TRUE(rt.Spawn([&] {
        if (rt.WaitForStop()) {
            (void)rt.CancelAll();
        }
    }));
    ASSERT_TRUE(rt.Spawn([&] {
        auto buf = rt.GetBuffer(SizeClass::K4);
        ASSERT_TRUE(buf.has_value());
        parked.count_down();
        read_res =
            rt.Read(rfd, *buf, 1, static_cast<std::uint64_t>(-1), 0, std::chrono::seconds(30));
    }));

    std::jthread stopper([&] {
        parked.wait();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        ss.request_stop();
    });

    rt.Run(ss.get_token());

    ASSERT_FALSE(read_res.has_value());
    EXPECT_EQ(read_res.error(), std::errc::operation_canceled);
}

TEST(RuntimeTest, DirectYieldToFinishingFiberRecyclesTarget) {
    struct OnExit {
        bool* flag;
        explicit OnExit(bool* f) : flag(f) {}
        ~OnExit() {
            if (flag != nullptr) {
                *flag = true;
            }
        }
        OnExit(OnExit&& o) noexcept : flag(std::exchange(o.flag, nullptr)) {}
        OnExit& operator=(OnExit&&) = delete;
    };

    Runtime rt({.max_fibers = 4});
    bool a_done = false;
    bool b_destroyed = false;
    bool c_ran = false;

    ASSERT_TRUE(rt.Spawn([&] {
        rt.Yield();  // switches directly to B; B finishes and suspends to scheduler
        EXPECT_TRUE(b_destroyed);
        // Pool slot freed by B must be reusable without disturbing live A.
        EXPECT_TRUE(rt.Spawn([&] { c_ran = true; }));
        rt.Yield();
        a_done = true;
    }));
    ASSERT_TRUE(rt.Spawn([guard = OnExit(&b_destroyed)] { (void)guard; }));

    rt.Run({});
    EXPECT_TRUE(b_destroyed);
    EXPECT_TRUE(c_ran);
    EXPECT_TRUE(a_done);
}
