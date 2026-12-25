#include "tinyio-next/runtime.hpp"

#include <cstddef>
#include <memory>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

using namespace tinyio::next;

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
    Runtime rt({.max_fibers = 4});
    EXPECT_DEATH((void)rt.Spawn({}), "Cannot spawn an empty function");
    EXPECT_DEATH((void)rt.Spawn(nullptr), "Cannot spawn an empty function");
}
