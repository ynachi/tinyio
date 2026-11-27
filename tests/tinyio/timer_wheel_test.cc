#include "tinyio/detail/timer_wheel.hpp"

#include <cstdint>
#include <limits>
#include <vector>

#include <gtest/gtest.h>

// Unit tests for the 4-level x 64-slot intrusive 1 ms TimerWheel + overflow list.

namespace {

using namespace tinyio::detail;

struct Fibers {
    std::vector<fiber::Fiber> fibers;

    explicit Fibers(const size_t n) : fibers(n) {}

    fiber::Fiber* At(const size_t i) { return &fibers[i]; }
};

constexpr uint64_t k_base = 1ULL << 40;
constexpr uint64_t k_horizon_ns = TimerWheel::k_max_wheel_ticks * TimerWheel::k_tick_ns;

}  // namespace

TEST(TimerWheelTest, ArmDisarmAreCounted) {
    Fibers fs{3};
    TimerWheel wheel;

    wheel.Arm(fs.At(0), k_base + 5, k_base);
    wheel.Arm(fs.At(1), k_base + 7, k_base);
    wheel.Arm(fs.At(2), k_base + 9, k_base);
    EXPECT_TRUE(wheel.HasArmed());

    wheel.Disarm(fs.At(0));
    wheel.Disarm(fs.At(0));  // idempotent
    EXPECT_TRUE(wheel.HasArmed());

    wheel.Disarm(fs.At(1));
    wheel.Disarm(fs.At(2));
    EXPECT_FALSE(wheel.HasArmed());
}

TEST(TimerWheelTest, DisarmMiddleHeadTailKeepsInvariant) {
    Fibers fs{6};
    TimerWheel wheel;

    // Arm all 6 into the same L0 slot (diff < 1 ms).
    for (size_t i = 0; i < 6; ++i) {
        wheel.Arm(fs.At(i), k_base + 1000 * i, k_base);
    }

    // Remove middle, head (last inserted = 5), and tail (0) in scrambled order.
    wheel.Disarm(fs.At(2));
    EXPECT_FALSE(fs.At(2)->timer_armed);

    wheel.Disarm(fs.At(5));
    wheel.Disarm(fs.At(0));
    wheel.Disarm(fs.At(4));
    wheel.Disarm(fs.At(3));
    wheel.Disarm(fs.At(1));
    EXPECT_FALSE(wheel.HasArmed());
}

TEST(TimerWheelTest, ExpireFiresOnlyOverdueDeadlines) {
    Fibers fs{4};
    TimerWheel wheel;

    // All four deadlines share one 1 ms slot; two have passed at k_base + 2.
    wheel.Arm(fs.At(0), k_base + 1, k_base);
    wheel.Arm(fs.At(1), k_base + 2, k_base);
    wheel.Arm(fs.At(2), k_base + 3, k_base);
    wheel.Arm(fs.At(3), k_base + 4, k_base);

    std::vector<fiber::Fiber*> expired;
    wheel.Expire(k_base + 2, [&](fiber::Fiber* f) noexcept { expired.push_back(f); });

    ASSERT_EQ(expired.size(), 2u);
    EXPECT_FALSE(fs.At(0)->timer_armed);
    EXPECT_FALSE(fs.At(1)->timer_armed);
    EXPECT_EQ(fs.At(0)->operation.deadline_ns, 0u);
    EXPECT_TRUE(fs.At(2)->timer_armed);
    EXPECT_TRUE(fs.At(3)->timer_armed);
    EXPECT_TRUE(wheel.HasArmed());

    wheel.Disarm(fs.At(2));
    wheel.Disarm(fs.At(3));
    EXPECT_FALSE(wheel.HasArmed());
}

TEST(TimerWheelTest, ExpireCatchesUpAfterLag) {
    Fibers fs{2};
    TimerWheel wheel;

    wheel.Arm(fs.At(0), k_base + 1, k_base);
    wheel.Arm(fs.At(1), k_base + 500 * TimerWheel::k_tick_ns, k_base);

    std::vector<fiber::Fiber*> expired;
    wheel.Expire(k_base + 50'000 * TimerWheel::k_tick_ns,
                 [&](fiber::Fiber* f) noexcept { expired.push_back(f); });

    EXPECT_EQ(expired.size(), 2u);
    EXPECT_FALSE(wheel.HasArmed());
}

TEST(TimerWheelTest, RearmInsideExpireCallback) {
    Fibers fs{2};
    TimerWheel wheel;

    const uint64_t far = k_base + 3 * TimerWheel::k_tick_ns;
    wheel.Arm(fs.At(0), k_base + 1, k_base);
    wheel.Arm(fs.At(1), far, k_base);

    std::vector<fiber::Fiber*> expired;
    wheel.Expire(k_base + 2, [&](fiber::Fiber* f) noexcept {
        expired.push_back(f);
        if (f == fs.At(0)) {
            wheel.Arm(f, far, k_base + 2);
        }
    });

    ASSERT_EQ(expired.size(), 1u);
    EXPECT_EQ(expired[0], fs.At(0));
    EXPECT_TRUE(fs.At(0)->timer_armed);
    EXPECT_TRUE(fs.At(1)->timer_armed);

    std::vector<fiber::Fiber*> second_pass;
    wheel.Expire(far - 1, [&](fiber::Fiber* f) noexcept { second_pass.push_back(f); });
    EXPECT_TRUE(second_pass.empty());
    EXPECT_TRUE(wheel.HasArmed());
}

TEST(TimerWheelTest, CallbackDisarmsAnotherArmedFiber) {
    Fibers fs{3};
    TimerWheel wheel;

    wheel.Arm(fs.At(0), k_base + 1, k_base);
    wheel.Arm(fs.At(1), k_base + 2 * TimerWheel::k_tick_ns, k_base);
    wheel.Arm(fs.At(2), k_base + 100 * TimerWheel::k_tick_ns, k_base);

    std::vector<fiber::Fiber*> expired;
    wheel.Expire(k_base + 10, [&](fiber::Fiber* f) noexcept {
        expired.push_back(f);
        wheel.Disarm(fs.At(1));
        wheel.Disarm(fs.At(2));
    });

    ASSERT_EQ(expired.size(), 1u);
    EXPECT_EQ(expired[0], fs.At(0));
    EXPECT_FALSE(fs.At(1)->timer_armed);
    EXPECT_FALSE(fs.At(2)->timer_armed);
    EXPECT_FALSE(wheel.HasArmed());
}

TEST(TimerWheelTest, CascadesAcrossAllLevels) {
    Fibers fs{4};
    TimerWheel wheel;

    const uint64_t d0 = k_base + 10 * TimerWheel::k_tick_ns;         // L0: 10 ms
    const uint64_t d1 = k_base + 500 * TimerWheel::k_tick_ns;        // L1: 500 ms
    const uint64_t d2 = k_base + 30'000 * TimerWheel::k_tick_ns;     // L2: 30 s
    const uint64_t d3 = k_base + 3'600'000 * TimerWheel::k_tick_ns;  // L3: 1 hr

    wheel.Arm(fs.At(0), d0, k_base);
    wheel.Arm(fs.At(1), d1, k_base);
    wheel.Arm(fs.At(2), d2, k_base);
    wheel.Arm(fs.At(3), d3, k_base);

    // Step through NsUntilNext wakeups and verify each timer fires within 1 ms of its deadline.
    uint64_t now = k_base;
    std::vector<std::pair<fiber::Fiber*, uint64_t>> fired;
    for (int steps = 0; steps < 64 && wheel.HasArmed(); ++steps) {
        const auto wait = wheel.NsUntilNext(now);
        ASSERT_TRUE(wait.has_value());
        now += *wait;
        wheel.Expire(now, [&](fiber::Fiber* f) noexcept { fired.emplace_back(f, now); });
    }

    ASSERT_FALSE(wheel.HasArmed());
    ASSERT_EQ(fired.size(), 4u);
    EXPECT_EQ(fired[0].first, fs.At(0));
    EXPECT_GE(fired[0].second, d0);
    EXPECT_LE(fired[0].second, d0 + TimerWheel::k_tick_ns);

    EXPECT_EQ(fired[1].first, fs.At(1));
    EXPECT_GE(fired[1].second, d1);
    EXPECT_LE(fired[1].second, d1 + TimerWheel::k_tick_ns);

    EXPECT_EQ(fired[2].first, fs.At(2));
    EXPECT_GE(fired[2].second, d2);
    EXPECT_LE(fired[2].second, d2 + TimerWheel::k_tick_ns);

    EXPECT_EQ(fired[3].first, fs.At(3));
    EXPECT_GE(fired[3].second, d3);
    EXPECT_LE(fired[3].second, d3 + TimerWheel::k_tick_ns);
}

TEST(TimerWheelTest, OverflowFarDeadlineAndDisarm) {
    Fibers fs{2};
    TimerWheel wheel;

    const uint64_t far0 = k_base + k_horizon_ns + 5'000 * TimerWheel::k_tick_ns;
    const uint64_t far1 = far0 + 60'000 * TimerWheel::k_tick_ns;

    wheel.Arm(fs.At(0), far0, k_base);
    wheel.Arm(fs.At(1), far1, k_base);

    // Disarm one directly from overflow.
    wheel.Disarm(fs.At(1));
    EXPECT_FALSE(fs.At(1)->timer_armed);
    EXPECT_TRUE(wheel.HasArmed());

    // NsUntilNext must not wake early before far0 enters the 4.66h wheel horizon.
    const auto until = wheel.NsUntilNext(k_base);
    ASSERT_TRUE(until.has_value());
    EXPECT_GE(*until, 4'000 * TimerWheel::k_tick_ns);

    std::vector<fiber::Fiber*> expired;
    wheel.Expire(k_base + k_horizon_ns / 2,
                 [&](fiber::Fiber* f) noexcept { expired.push_back(f); });
    EXPECT_TRUE(expired.empty());
    EXPECT_TRUE(fs.At(0)->timer_armed);

    // Once far0 enters the horizon, it migrates into the wheel and stays armed until far0.
    wheel.Expire(far0 - 10 * TimerWheel::k_tick_ns,
                 [&](fiber::Fiber* f) noexcept { expired.push_back(f); });
    EXPECT_TRUE(expired.empty());
    EXPECT_TRUE(fs.At(0)->timer_armed);

    const auto near_until = wheel.NsUntilNext(far0 - 10 * TimerWheel::k_tick_ns);
    ASSERT_TRUE(near_until.has_value());
    EXPECT_LE(*near_until, 11 * TimerWheel::k_tick_ns);

    wheel.Expire(far0, [&](fiber::Fiber* f) noexcept { expired.push_back(f); });
    ASSERT_EQ(expired.size(), 1u);
    EXPECT_EQ(expired[0], fs.At(0));
    EXPECT_FALSE(wheel.HasArmed());
}

TEST(TimerWheelTest, ManyFarTimersDoNotSpinIdleLoop) {
    constexpr size_t k_count = 1000;
    Fibers l2_fibers{k_count};
    Fibers ovf_fibers{k_count};
    TimerWheel wheel;

    const uint64_t l2_due = k_base + 30'000 * TimerWheel::k_tick_ns;
    const uint64_t ovf_due = k_base + k_horizon_ns + 10'000 * TimerWheel::k_tick_ns;
    for (size_t i = 0; i < k_count; ++i) {
        wheel.Arm(l2_fibers.At(i), l2_due + i * 1000, k_base);
        wheel.Arm(ovf_fibers.At(i), ovf_due + i * 1000, k_base);
    }

    const auto until = wheel.NsUntilNext(k_base);
    ASSERT_TRUE(until.has_value());
    // Next wakeup is at least several seconds out, not every 1 ms tick.
    EXPECT_GE(*until, 4'000 * TimerWheel::k_tick_ns);

    size_t fired = 0;
    wheel.Expire(l2_due + k_count * 1000, [&](fiber::Fiber*) noexcept { ++fired; });
    EXPECT_EQ(fired, k_count);
    EXPECT_TRUE(wheel.HasArmed());

    const auto next_until = wheel.NsUntilNext(l2_due + k_count * 1000);
    ASSERT_TRUE(next_until.has_value());
    EXPECT_GE(*next_until, 4'000 * TimerWheel::k_tick_ns);

    wheel.Expire(ovf_due + k_count * 1000, [&](fiber::Fiber*) noexcept { ++fired; });
    EXPECT_EQ(fired, 2 * k_count);
    EXPECT_FALSE(wheel.HasArmed());
}

TEST(TimerWheelTest, InterleavedArmDisarmExpireStress) {
    Fibers fs{64};
    TimerWheel wheel;

    uint64_t now = k_base;
    for (uint64_t round = 0; round < 40; ++round) {
        for (size_t i = 0; i < fs.fibers.size(); ++i) {
            if (!fs.At(i)->timer_armed) {
                uint64_t offset = (round + 1 + (i % 7)) * TimerWheel::k_tick_ns;
                if (i % 11 == 0) {
                    offset += 100 * TimerWheel::k_tick_ns;  // L1
                } else if (i % 17 == 0) {
                    offset += k_horizon_ns + 5000 * TimerWheel::k_tick_ns;  // overflow
                }
                wheel.Arm(fs.At(i), k_base + offset, now);
            }
            if (i % 3 == 0 && fs.At(i)->timer_armed) {
                wheel.Disarm(fs.At(i));
            }
        }
        now += TimerWheel::k_tick_ns;
        wheel.Expire(now, [](fiber::Fiber*) noexcept {});
    }
    wheel.Expire(now + k_horizon_ns + 100'000 * TimerWheel::k_tick_ns,
                 [](fiber::Fiber*) noexcept {});

    EXPECT_FALSE(wheel.HasArmed());
    for (size_t i = 0; i < fs.fibers.size(); ++i) {
        EXPECT_FALSE(fs.At(i)->timer_armed);
    }
}

TEST(TimerWheelTest, NsUntilNextEmptyIsNullopt) {
    TimerWheel wheel;
    EXPECT_FALSE(wheel.NsUntilNext(k_base).has_value());
}

TEST(TimerWheelTest, ArmDeadlineInPastFiresOnNextExpire) {
    Fibers fs{1};
    TimerWheel wheel;

    const uint64_t now = k_base + 10 * TimerWheel::k_tick_ns;
    wheel.Expire(now, [](fiber::Fiber*) noexcept {});

    wheel.Arm(fs.At(0), k_base + 2 * TimerWheel::k_tick_ns, now);

    std::vector<fiber::Fiber*> expired;
    wheel.Expire(now, [&](fiber::Fiber* f) noexcept { expired.push_back(f); });
    ASSERT_EQ(expired.size(), 1u);
    EXPECT_EQ(expired[0], fs.At(0));
    EXPECT_FALSE(wheel.HasArmed());
}

TEST(TimerWheelTest, IdleGapAfterEmptyWheelResetsLastTick) {
    Fibers fs{2};
    TimerWheel wheel;

    wheel.Arm(fs.At(0), k_base + TimerWheel::k_tick_ns, k_base);
    std::vector<fiber::Fiber*> first;
    wheel.Expire(k_base + 2 * TimerWheel::k_tick_ns,
                 [&](fiber::Fiber* f) noexcept { first.push_back(f); });
    ASSERT_EQ(first.size(), 1u);
    EXPECT_FALSE(wheel.HasArmed());

    const uint64_t after_idle = k_base + 3 * k_horizon_ns;
    const uint64_t due = after_idle + 2 * TimerWheel::k_tick_ns;
    wheel.Arm(fs.At(1), due, after_idle);

    std::vector<fiber::Fiber*> early;
    wheel.Expire(after_idle, [&](fiber::Fiber* f) noexcept { early.push_back(f); });
    EXPECT_TRUE(early.empty());
    EXPECT_TRUE(wheel.HasArmed());

    std::vector<fiber::Fiber*> fired;
    wheel.Expire(due, [&](fiber::Fiber* f) noexcept { fired.push_back(f); });
    ASSERT_EQ(fired.size(), 1u);
    EXPECT_EQ(fired[0], fs.At(1));
    EXPECT_FALSE(wheel.HasArmed());
}

TEST(TimerWheelTest, MaxUint64DeadlineNeverSpuriouslyExpires) {
    Fibers fs{1};
    TimerWheel wheel;

    wheel.Arm(fs.At(0), std::numeric_limits<uint64_t>::max(), k_base);

    std::vector<fiber::Fiber*> expired;
    wheel.Expire(k_base, [&](fiber::Fiber* f) noexcept { expired.push_back(f); });
    wheel.Expire(k_base + k_horizon_ns, [&](fiber::Fiber* f) noexcept { expired.push_back(f); });
    EXPECT_TRUE(expired.empty());
    EXPECT_TRUE(wheel.HasArmed());

    wheel.Disarm(fs.At(0));
    EXPECT_FALSE(wheel.HasArmed());
}
