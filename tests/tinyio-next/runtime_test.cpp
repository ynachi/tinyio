#include "tinyio-next/runtime.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <latch>
#include <limits>
#include <memory>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

using namespace tinyio::next;

static_assert(noexcept(std::declval<Runtime&>().Read(0, nullptr, 0, std::uint64_t{0})));
static_assert(noexcept(std::declval<Runtime&>().Write(0, nullptr, 0, std::uint64_t{0})));
static_assert(noexcept(std::declval<Runtime&>().Fdatasync(0)));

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

TEST(RuntimeTest, FileWriteFdatasyncAndReadAtOffset) {
    std::string tmpl = "/tmp/tinyio_next_io_test_XXXXXX";
    const int fd = ::mkstemp(tmpl.data());
    ASSERT_GE(fd, 0);
    struct TempFileGuard {
        int fd;
        std::string path;
        ~TempFileGuard() {
            ::close(fd);
            ::unlink(path.c_str());
        }
    } cleanup{.fd = fd, .path = tmpl};

    Runtime rt(UringID{0}, {.max_fibers = 4, .ring_cfg = {.sq_entries = 64}});
    constexpr std::string_view k_first = "header-block";
    constexpr std::string_view k_second = "wal-payload-at-4k";
    constexpr std::uint64_t k_second_offset = 4096;

    std::string read_first(k_first.size(), '\0');
    std::string read_second(k_second.size(), '\0');

    ASSERT_TRUE(rt.Spawn([&] {
        auto w1 = rt.Write(fd, k_first.data(), static_cast<unsigned>(k_first.size()), 0);
        ASSERT_TRUE(w1.has_value());
        EXPECT_EQ(*w1, k_first.size());

        auto w2 =
            rt.Write(fd, k_second.data(), static_cast<unsigned>(k_second.size()), k_second_offset);
        ASSERT_TRUE(w2.has_value());
        EXPECT_EQ(*w2, k_second.size());

        auto sync_res = rt.Fdatasync(fd);
        ASSERT_TRUE(sync_res.has_value());

        auto r1 = rt.Read(fd, read_first.data(), static_cast<unsigned>(read_first.size()), 0);
        ASSERT_TRUE(r1.has_value());
        EXPECT_EQ(*r1, read_first.size());

        auto r2 = rt.Read(fd, read_second.data(), static_cast<unsigned>(read_second.size()),
                          k_second_offset);
        ASSERT_TRUE(r2.has_value());
        EXPECT_EQ(*r2, read_second.size());
    }));

    rt.Run({});
    EXPECT_EQ(read_first, k_first);
    EXPECT_EQ(read_second, k_second);
}

TEST(RuntimeTest, PipeReadWriteWithCurrentOffset) {
    std::array<int, 2> fds{-1, -1};
    ASSERT_EQ(::pipe2(fds.data(), O_CLOEXEC), 0);
    struct PipeGuard {
        std::array<int, 2> fds;
        ~PipeGuard() {
            for (const int fd : fds) {
                if (fd >= 0) {
                    ::close(fd);
                }
            }
        }
    } cleanup{.fds = fds};

    constexpr std::uint64_t k_current_pos = std::numeric_limits<std::uint64_t>::max();
    constexpr std::string_view k_msg = "pipe-via-uint64-max";
    std::string received(k_msg.size(), '\0');

    Runtime rt(UringID{0}, {.max_fibers = 4, .ring_cfg = {.sq_entries = 64}});

    ASSERT_TRUE(rt.Spawn([&] {
        auto r =
            rt.Read(fds[0], received.data(), static_cast<unsigned>(received.size()), k_current_pos);
        ASSERT_TRUE(r.has_value());
        EXPECT_EQ(*r, k_msg.size());
    }));

    ASSERT_TRUE(rt.Spawn([&] {
        auto w = rt.Write(fds[1], k_msg.data(), static_cast<unsigned>(k_msg.size()), k_current_pos);
        ASSERT_TRUE(w.has_value());
        EXPECT_EQ(*w, k_msg.size());
    }));

    rt.Run({});
    EXPECT_EQ(received, k_msg);
}

TEST(RuntimeTest, IoErrorPropagatesErrno) {
    Runtime rt(UringID{0}, {.max_fibers = 4, .ring_cfg = {.sq_entries = 64}});
    bool checked = false;

    ASSERT_TRUE(rt.Spawn([&] {
        std::array<char, 8> buf{};
        auto r = rt.Read(-1, buf.data(), static_cast<unsigned>(buf.size()), 0);
        ASSERT_FALSE(r.has_value());
        EXPECT_EQ(r.error(), std::errc::bad_file_descriptor);

        auto w = rt.Write(-1, buf.data(), static_cast<unsigned>(buf.size()), 0);
        ASSERT_FALSE(w.has_value());
        EXPECT_EQ(w.error(), std::errc::bad_file_descriptor);

        auto s = rt.Fdatasync(-1);
        ASSERT_FALSE(s.has_value());
        EXPECT_EQ(s.error(), std::errc::bad_file_descriptor);
        checked = true;
    }));

    rt.Run({});
    EXPECT_TRUE(checked);
}

TEST(RuntimeDeathTest, IoOutsideFiberAborts) {
    Runtime rt(UringID{0}, {.max_fibers = 4, .ring_cfg = {.sq_entries = 64}});
    std::array<char, 4> buf{};
    EXPECT_DEATH((void)rt.Read(0, buf.data(), 4, 0),
                 "I/O must only be called from a running fiber");
    EXPECT_DEATH((void)rt.Write(1, buf.data(), 4, 0),
                 "I/O must only be called from a running fiber");
    EXPECT_DEATH((void)rt.Fdatasync(1), "I/O must only be called from a running fiber");
}

TEST(RuntimeTest, DroppedStopSourceWithArmedWakeExits) {
    std::array<int, 2> p{-1, -1};
    ASSERT_EQ(::pipe2(p.data(), O_CLOEXEC), 0);

    Runtime rt(UringID{0}, {.max_fibers = 4, .ring_cfg = {.sq_entries = 64}});
    std::stop_source ss;
    std::stop_token st = ss.get_token();
    std::latch parked(1);
    char ch = '\0';

    ASSERT_TRUE(rt.Spawn([&] {
        parked.count_down();
        ASSERT_TRUE(rt.Read(p[0], &ch, 1, static_cast<std::uint64_t>(-1)).has_value());
    }));

    std::jthread writer([&parked, w = p[1], owned = std::move(ss)]() mutable {
        parked.wait();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));  // let Run() arm wake_fd
        {
            const auto drop = std::move(owned);  // ~stop_source() without request_stop()
        }
        ASSERT_EQ(::write(w, "x", 1), 1);
    });

    rt.Run(st);
    writer.join();
    ::close(p[0]);
    ::close(p[1]);
    EXPECT_EQ(ch, 'x');
}

TEST(RuntimeTest, CpuYieldAlongsideInFlightIo) {
    std::array<int, 2> p{-1, -1};
    ASSERT_EQ(::pipe2(p.data(), O_CLOEXEC), 0);

    Runtime rt(UringID{0}, {.max_fibers = 4, .ring_cfg = {.sq_entries = 64}});
    std::latch parked(1);
    bool io_done = false;
    char ch = '\0';

    ASSERT_TRUE(rt.Spawn([&] {
        parked.count_down();
        ASSERT_TRUE(rt.Read(p[0], &ch, 1, static_cast<std::uint64_t>(-1)).has_value());
        io_done = true;
    }));
    ASSERT_TRUE(rt.Spawn([&] {
        while (!io_done) {
            rt.Yield();
        }
    }));

    std::jthread writer([&parked, w = p[1]] {
        parked.wait();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        ASSERT_EQ(::write(w, "z", 1), 1);
    });

    rt.Run({});
    writer.join();
    ::close(p[0]);
    ::close(p[1]);
    EXPECT_EQ(ch, 'z');
}
