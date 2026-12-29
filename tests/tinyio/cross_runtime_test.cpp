#include <fcntl.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <latch>
#include <stop_token>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "tinyio/runtime.hpp"

namespace tinyio {
namespace {

TEST(CrossRuntimeTest, SelfCall) {
    Runtime rt;
    int x = 0;
    EXPECT_TRUE(rt.Spawn([&] {
        auto r = rt.Call(rt, [&] { x = 42; });
        EXPECT_TRUE(r.has_value());
    }));
    rt.Run({});
    EXPECT_EQ(x, 42);
}

TEST(CrossRuntimeTest, PingPongSequentialWithEmptyStopToken) {
    Runtime dst;
    Runtime src;
    std::stop_source stop_dst;

    std::uint64_t dst_counter = 0;
    std::jthread dst_thread([&] { dst.Run(stop_dst.get_token()); });

    constexpr int k_iters = 5000;
    int ok = 0;
    EXPECT_TRUE(src.Spawn([&] {
        for (int i = 0; i < k_iters; ++i) {
            std::uint64_t seen = 0;
            auto r = src.Call(dst, [&] { seen = ++dst_counter; });
            ASSERT_TRUE(r.has_value());
            EXPECT_EQ(seen, static_cast<std::uint64_t>(i + 1));
            ++ok;
        }
        stop_dst.request_stop();
    }));
    // Empty stop_token on src verifies in_flight_remote_ > 0 arms wake_fd and prevents exit.
    src.Run({});
    dst_thread.join();

    EXPECT_EQ(ok, k_iters);
    EXPECT_EQ(dst_counter, static_cast<std::uint64_t>(k_iters));
}

TEST(CrossRuntimeTest, FanInConcurrentCalls) {
    constexpr int k_producers = 3;
    constexpr int k_fibers_per_producer = 16;
    constexpr int k_calls_per_fiber = 300;
    constexpr std::uint64_t k_expected =
        static_cast<std::uint64_t>(k_producers * k_fibers_per_producer * k_calls_per_fiber);

    Runtime dst;
    std::stop_source stop_dst;
    std::uint64_t dst_sum = 0;
    std::jthread dst_thread([&] { dst.Run(stop_dst.get_token()); });

    std::vector<std::jthread> producers;
    std::atomic<int> done_producers{0};
    for (int p = 0; p < k_producers; ++p) {
        producers.emplace_back([&] {
            Runtime src;
            for (int f = 0; f < k_fibers_per_producer; ++f) {
                EXPECT_TRUE(src.Spawn([&] {
                    for (int i = 0; i < k_calls_per_fiber; ++i) {
                        auto r = src.Call(dst, [&] { ++dst_sum; });
                        ASSERT_TRUE(r.has_value());
                    }
                }));
            }
            src.Run({});
            if (done_producers.fetch_add(1, std::memory_order_acq_rel) + 1 == k_producers) {
                stop_dst.request_stop();
            }
        });
    }

    producers.clear();
    dst_thread.join();
    EXPECT_EQ(dst_sum, k_expected);
}

TEST(CrossRuntimeTest, BidirectionalConcurrentCalls) {
    constexpr int k_fibers = 32;
    constexpr int k_calls = 300;
    constexpr std::uint64_t k_expected = static_cast<std::uint64_t>(k_fibers * k_calls);

    Runtime rt_a;
    Runtime rt_b;
    std::stop_source stop_a;
    std::stop_source stop_b;
    std::uint64_t count_on_a = 0;
    std::uint64_t count_on_b = 0;
    std::atomic<int> done_senders{0};

    auto run_side = [&](Runtime& self, Runtime& peer, std::uint64_t& peer_count,
                        std::stop_source& my_stop) {
        std::atomic<int> local_done{0};
        for (int f = 0; f < k_fibers; ++f) {
            EXPECT_TRUE(self.Spawn([&] {
                for (int i = 0; i < k_calls; ++i) {
                    auto r = self.Call(peer, [&] { ++peer_count; });
                    ASSERT_TRUE(r.has_value());
                }
                if (local_done.fetch_add(1, std::memory_order_acq_rel) + 1 == k_fibers) {
                    if (done_senders.fetch_add(1, std::memory_order_acq_rel) + 1 == 2) {
                        stop_a.request_stop();
                        stop_b.request_stop();
                    }
                }
            }));
        }
        self.Run(my_stop.get_token());
    };

    std::jthread ta([&] { run_side(rt_a, rt_b, count_on_b, stop_a); });
    std::jthread tb([&] { run_side(rt_b, rt_a, count_on_a, stop_b); });
    ta.join();
    tb.join();

    EXPECT_EQ(count_on_a, k_expected);
    EXPECT_EQ(count_on_b, k_expected);
}

TEST(CrossRuntimeTest, PostBeforeRunDrainsInFifoOrder) {
    Runtime dst;
    std::vector<int> order;
    for (int i = 0; i < 64; ++i) {
        EXPECT_TRUE(dst.Post([&order, i] { order.push_back(i); }));
    }
    dst.Run({});

    ASSERT_EQ(order.size(), 64U);
    for (int i = 0; i < 64; ++i) {
        EXPECT_EQ(order[static_cast<std::size_t>(i)], i);
    }
}

TEST(CrossRuntimeTest, PostExceedingTickBatchInterleavesWithLocalFibers) {
    constexpr std::size_t k_batch = 256;  // k_max_remote_per_tick
    constexpr std::size_t k_total = 1000;

    Runtime dst;
    std::vector<std::size_t> order;
    order.reserve(k_total);
    for (std::size_t i = 0; i < k_total; ++i) {
        EXPECT_TRUE(dst.Post([&order, i] { order.push_back(i); }));
    }

    std::vector<std::size_t> seen_by_local;
    EXPECT_TRUE(dst.Spawn([&] {
        while (order.size() < k_total) {
            seen_by_local.push_back(order.size());
            dst.Yield();
        }
        seen_by_local.push_back(order.size());
    }));

    dst.Run({});

    ASSERT_EQ(order.size(), k_total);
    for (std::size_t i = 0; i < k_total; ++i) {
        EXPECT_EQ(order[i], i);
    }
    ASSERT_EQ(seen_by_local.size(), 4U);
    EXPECT_EQ(seen_by_local[0], k_batch);
    EXPECT_EQ(seen_by_local[1], 2 * k_batch);
    EXPECT_EQ(seen_by_local[2], 3 * k_batch);
    EXPECT_EQ(seen_by_local[3], k_total);
}

TEST(CrossRuntimeTest, PostFromFibers) {
    constexpr int k_producers = 3;
    constexpr int k_msgs = 1000;
    constexpr std::uint64_t k_expected = static_cast<std::uint64_t>(k_producers * k_msgs);

    Runtime dst;
    std::stop_source stop_dst;
    std::uint64_t received = 0;
    std::jthread dst_thread([&] { dst.Run(stop_dst.get_token()); });

    std::vector<std::jthread> producers;
    for (int p = 0; p < k_producers; ++p) {
        producers.emplace_back([&] {
            Runtime src;
            EXPECT_TRUE(src.Spawn([&] {
                for (int i = 0; i < k_msgs; ++i) {
                    EXPECT_TRUE(dst.Post([&] {
                        if (++received == k_expected) {
                            stop_dst.request_stop();
                        }
                    }));
                }
            }));
            src.Run({});
        });
    }

    producers.clear();
    dst_thread.join();
    EXPECT_EQ(received, k_expected);
}

TEST(CrossRuntimeTest, ExternalStdThreadsPost) {
    constexpr int k_threads = 4;
    constexpr int k_msgs = 2000;
    constexpr std::uint64_t k_expected = static_cast<std::uint64_t>(k_threads * k_msgs);

    Runtime dst;
    std::stop_source stop_dst;
    std::uint64_t received = 0;
    std::jthread dst_thread([&] { dst.Run(stop_dst.get_token()); });

    std::vector<std::jthread> callers;
    for (int t = 0; t < k_threads; ++t) {
        callers.emplace_back([&] {
            for (int i = 0; i < k_msgs; ++i) {
                EXPECT_TRUE(dst.Post([&] {
                    if (++received == k_expected) {
                        stop_dst.request_stop();
                    }
                }));
            }
        });
    }
    callers.clear();
    dst_thread.join();
    EXPECT_EQ(received, k_expected);
}

TEST(CrossRuntimeTest, CallCanSpawnFiberOnDestination) {
    Runtime dst;
    Runtime src;
    std::stop_source stop_dst;
    bool fiber_ran = false;
    std::jthread dst_thread([&] { dst.Run(stop_dst.get_token()); });

    EXPECT_TRUE(src.Spawn([&] {
        bool spawned = false;
        auto r = src.Call(dst, [&] {
            spawned = dst.Spawn([&] {
                fiber_ran = true;
                stop_dst.request_stop();
            });
        });
        ASSERT_TRUE(r.has_value());
        EXPECT_TRUE(spawned);
    }));
    src.Run({});
    dst_thread.join();
    EXPECT_TRUE(fiber_ran);
}

TEST(CrossRuntimeTest, WakeFromParkedSleep) {
    Runtime dst;
    Runtime src;
    std::stop_source stop_dst;
    std::uint64_t count = 0;
    std::jthread dst_thread([&] { dst.Run(stop_dst.get_token()); });

    EXPECT_TRUE(src.Spawn([&] {
        for (int i = 0; i < 50; ++i) {
            std::this_thread::sleep_for(std::chrono::microseconds(200));
            auto r = src.Call(dst, [&] { ++count; });
            ASSERT_TRUE(r.has_value());
        }
        stop_dst.request_stop();
    }));
    src.Run({});
    dst_thread.join();
    EXPECT_EQ(count, 50U);
}

TEST(CrossRuntimeTest, CallAndPostWakeRuntimeParkedOnLocalIoWithEmptyStopToken) {
    std::array<int, 2> p{-1, -1};
    ASSERT_EQ(::pipe2(p.data(), O_CLOEXEC), 0);
    UniqueFd rfd{p[0]};
    UniqueFd wfd{p[1]};

    Runtime dst({.max_fibers = 4,
                 .ring_cfg = {.sq_entries = 64},
                 .buffer_pools = BufferPoolConfig{}.Set(SizeClass::K4, 1)});
    std::latch parked(1);
    char ch = '\0';

    EXPECT_TRUE(dst.Spawn([&] {
        auto buf = dst.GetBuffer(SizeClass::K4);
        ASSERT_TRUE(buf.has_value());
        parked.count_down();
        auto n = dst.Read(rfd, *buf, 1, static_cast<std::uint64_t>(-1));
        ASSERT_TRUE(n.has_value());
        EXPECT_EQ(*n, 1U);
        ch = static_cast<char>(*buf->Data());
    }));

    // Empty stop_token on dst: wake_fd and inbox_.sleeping must still be armed when
    // dst blocks on local I/O so incoming Call()/Post() do not lose wakeups.
    std::jthread dst_thread([&] { dst.Run({}); });

    parked.wait();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));

    Runtime src;
    int call_count = 0;
    bool post_ran = false;
    EXPECT_TRUE(src.Spawn([&] {
        auto r = src.Call(dst, [&] { ++call_count; });
        ASSERT_TRUE(r.has_value());
        EXPECT_TRUE(dst.Post([&] {
            post_ran = true;
            ASSERT_EQ(::write(wfd.Get(), "w", 1), 1);
        }));
    }));
    src.Run({});
    dst_thread.join();

    EXPECT_EQ(call_count, 1);
    EXPECT_TRUE(post_ran);
    EXPECT_EQ(ch, 'w');
}

TEST(CrossRuntimeDeathTest, DestroyedWithUndrainedPostAborts) {
    EXPECT_DEATH(
        {
            Runtime dst;
            (void)dst.Post([] {});
        },
        "Runtime destroyed with undrained inbox tasks");
}

}  // namespace
}  // namespace tinyio
