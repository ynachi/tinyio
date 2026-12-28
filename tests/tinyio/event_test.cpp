#include "tinyio/event.hpp"

#include <chrono>
#include <cstddef>
#include <latch>
#include <memory>
#include <optional>
#include <stop_token>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "tinyio/runtime.hpp"
#include "tinyio/uring.hpp"

using namespace tinyio;

TEST(EventTest, SetWakesAllWaitersInOrderAfterSetterContinues) {
    Runtime rt{UringID{0}, {.max_fibers = 8}};
    Event evt(rt);
    std::vector<std::string_view> log;

    for (const std::string_view name : {"A", "B", "C"}) {
        ASSERT_TRUE(rt.Spawn([&, name] {
            evt.Wait();
            log.emplace_back(name);
        }));
    }
    ASSERT_TRUE(rt.Spawn([&] {
        EXPECT_FALSE(evt.IsSet());
        evt.Set();
        EXPECT_TRUE(evt.IsSet());
        log.emplace_back("setter");
    }));

    rt.Run({});
    EXPECT_EQ(log, (std::vector<std::string_view>{"setter", "A", "B", "C"}));
}

TEST(EventTest, WaitAfterSetDoesNotSuspend) {
    Runtime rt(UringID{0}, {.max_fibers = 4});
    Event event(rt);
    std::vector<std::string_view> log;

    event.Set();  // allowed outside a fiber
    event.Set();  // no effect

    ASSERT_TRUE(rt.Spawn([&] {
        event.Wait();
        event.Wait();
        log.emplace_back("waiter");
    }));
    ASSERT_TRUE(rt.Spawn([&] { log.emplace_back("other"); }));

    rt.Run({});
    EXPECT_EQ(log, (std::vector<std::string_view>{"waiter", "other"}));
}

TEST(EventTest, ParentWaitsForChildUsingItsStack) {
    Runtime rt(UringID{0}, {.max_fibers = 4});
    int total = 0;

    ASSERT_TRUE(rt.Spawn([&] {
        for (int i = 0; i < 100; ++i) {
            Event done(rt);
            int result = 0;
            ASSERT_TRUE(rt.Spawn([&] {
                rt.Yield();
                result = 7;
                done.Set();
            }));
            done.Wait();
            total += result;
        }
    }));

    rt.Run({});
    EXPECT_EQ(total, 700);
}

TEST(EventTest, SetterMayDestroyEventBeforeWaitersRun) {
    Runtime rt(UringID{0}, {.max_fibers = 4});
    // On the heap, so that AddressSanitizer sees any use after destruction.
    auto event = std::make_unique<Event>(rt);
    bool woke = false;

    ASSERT_TRUE(rt.Spawn([&] {
        event->Wait();
        woke = true;
    }));
    ASSERT_TRUE(rt.Spawn([&] {
        event->Set();
        event.reset();
    }));

    rt.Run({});
    EXPECT_TRUE(woke);
}

TEST(EventTest, WakesMoreWaitersThanOneTickResumes) {
    constexpr std::size_t k_waiters = 1000;  // k_max_resume_per_tick is 256
    Runtime rt(UringID{0}, {.max_fibers = k_waiters + 1});
    Event event(rt);
    std::size_t woke = 0;

    for (std::size_t i = 0; i < k_waiters; ++i) {
        ASSERT_TRUE(rt.Spawn([&] {
            event.Wait();
            ++woke;
        }));
    }
    ASSERT_TRUE(rt.Spawn([&] {
        EXPECT_TRUE(rt.Sleep(std::chrono::milliseconds(5)).has_value());
        event.Set();
    }));

    rt.Run({});
    EXPECT_EQ(woke, k_waiters);
}

TEST(EventTest, StopDoesNotInterruptWaitButSetterStillWakesIt) {
    Runtime rt(UringID{0}, {.max_fibers = 4});
    std::stop_source ss;
    std::latch sleeping(1);
    Result<void> sleep_res = Err(std::errc::invalid_argument);
    bool set_before_wake = false;

    ASSERT_TRUE(rt.Spawn([&] {
        Event done(rt);
        ASSERT_TRUE(rt.Spawn([&] {
            sleeping.count_down();
            sleep_res = rt.Sleep(std::chrono::milliseconds(50));
            rt.Yield();
            done.Set();
        }));
        done.Wait();
        set_before_wake = done.IsSet();
    }));

    std::jthread stopper([&] {
        sleeping.wait();
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
        ss.request_stop();
    });

    rt.Run(ss.get_token());
    EXPECT_TRUE(sleep_res.has_value());
    EXPECT_TRUE(set_before_wake);
}

TEST(EventDeathTest, WaitOutsideFiberAborts) {
    Runtime rt(UringID{0}, {.max_fibers = 4});
    Event event(rt);
    EXPECT_DEATH(event.Wait(), "MUST be called only from a running fiber");
}

TEST(EventDeathTest, DestroyedWithWaitersAborts) {
    EXPECT_DEATH(
        {
            Runtime rt(UringID{0}, {.max_fibers = 4});
            std::optional<Event> event(std::in_place, rt);
            (void)rt.Spawn([&] { event->Wait(); });
            (void)rt.Spawn([&] { event.reset(); });
            rt.Run({});
        },
        "Event destroyed while fibers are waiting on it");
}

#ifndef NDEBUG
TEST(EventDeathTest, NeverSetIsReportedAsDeadlock) {
    EXPECT_DEATH(
        {
            Runtime rt(UringID{0}, {.max_fibers = 4});
            Event event(rt);
            (void)rt.Spawn([&] { event.Wait(); });
            rt.Run({});
        },
        "Deadlock");
}

TEST(EventDeathTest, SetFromAnotherThreadAborts) {
    EXPECT_DEATH(
        {
            Runtime rt(UringID{0}, {.max_fibers = 4});
            Event event(rt);
            rt.Run({});  // binds the Runtime to this thread
            std::jthread([&] { event.Set(); }).join();
        },
        "on the Runtime's thread");
}
#endif
