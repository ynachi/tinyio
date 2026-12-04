#include "tinyio/detail/op_registry.hpp"

#include <array>
#include <cerrno>
#include <cstdint>
#include <limits>

#include <gtest/gtest.h>

#include "tinyio/detail/fiber.hpp"

namespace {

using tinyio::detail::Op;
using tinyio::detail::OpRegistry;
using tinyio::detail::OpToken;
using tinyio::detail::fiber::Fiber;

static_assert(sizeof(Op) == 16);

constexpr OpToken k_wakeup_sentinel = 0xDEAD'C0DE'DEAD'C0DEULL;
constexpr OpToken k_fiber_cancel_sentinel = 0xDEAD'C0DE'DEAD'C0CCULL;

}  // namespace

TEST(OpRegistryTest, LifoWarmthOrder) {
    std::array<Fiber, 3> fibers{};
    OpRegistry reg(3);

    const OpToken a = reg.Acquire(&fibers[0]);
    const OpToken b = reg.Acquire(&fibers[1]);
    const OpToken c = reg.Acquire(&fibers[2]);

    EXPECT_EQ(OpRegistry::DecodeSlot(a), 0u);
    EXPECT_EQ(OpRegistry::DecodeSlot(b), 1u);
    EXPECT_EQ(OpRegistry::DecodeSlot(c), 2u);
    EXPECT_EQ(OpRegistry::DecodeGen(a), 0u);
    EXPECT_EQ(OpRegistry::DecodeGen(b), 0u);
    EXPECT_EQ(OpRegistry::DecodeGen(c), 0u);
    EXPECT_EQ(a >> 48U, 0u);
    EXPECT_EQ(b >> 48U, 0u);
    EXPECT_EQ(c >> 48U, 0u);

    EXPECT_EQ(reg.Complete(a, 123), &fibers[0]);
    EXPECT_EQ(reg.Release(a), 123);

    EXPECT_EQ(reg.Complete(c, -EAGAIN), &fibers[2]);
    EXPECT_EQ(reg.Release(c), -EAGAIN);

    // LIFO: last released (slot 2) pops first, then (slot 0).
    const OpToken d = reg.Acquire(&fibers[2]);
    const OpToken e = reg.Acquire(&fibers[0]);
    EXPECT_EQ(OpRegistry::DecodeSlot(d), 2u);
    EXPECT_EQ(OpRegistry::DecodeGen(d), 1u);
    EXPECT_EQ(OpRegistry::DecodeSlot(e), 0u);
    EXPECT_EQ(OpRegistry::DecodeGen(e), 1u);
}

TEST(OpRegistryTest, ExhaustionAndRecovery) {
    std::array<Fiber, 2> fibers{};
    OpRegistry reg;
    EXPECT_FALSE(reg.HasFreeSlot());
    EXPECT_EQ(reg.Available(), 0u);
    reg.Init(2);

    EXPECT_TRUE(reg.HasFreeSlot());
    EXPECT_EQ(reg.Available(), 2u);
    const OpToken a = reg.Acquire(&fibers[0]);
    EXPECT_TRUE(reg.HasFreeSlot());
    EXPECT_EQ(reg.Available(), 1u);
    const OpToken b = reg.Acquire(&fibers[1]);
    EXPECT_FALSE(reg.HasFreeSlot());
    EXPECT_EQ(reg.Available(), 0u);

    EXPECT_EQ(reg.Complete(b, 0), &fibers[1]);
    EXPECT_EQ(reg.Release(b), 0);
    EXPECT_TRUE(reg.HasFreeSlot());
    EXPECT_EQ(reg.Available(), 1u);

    const OpToken c = reg.Acquire(&fibers[1]);
    EXPECT_EQ(OpRegistry::DecodeSlot(c), OpRegistry::DecodeSlot(b));
    EXPECT_FALSE(reg.HasFreeSlot());
    EXPECT_EQ(reg.Available(), 0u);

    EXPECT_EQ(reg.Complete(a, 1), &fibers[0]);
    EXPECT_EQ(reg.Release(a), 1);
    EXPECT_TRUE(reg.HasFreeSlot());
    EXPECT_EQ(reg.Available(), 1u);
}

TEST(OpRegistryTest, TryMarkCanceledIdempotenceAndAba) {
    Fiber f{};
    OpRegistry reg(1);

    const OpToken tok1 = reg.Acquire(&f);
    EXPECT_TRUE(reg.IsInFlight(tok1));
    EXPECT_TRUE(reg.IsInFlight(tok1));  // read-only: does not mutate state
    EXPECT_TRUE(reg.TryMarkCanceled(tok1));
    EXPECT_FALSE(reg.IsInFlight(tok1));
    EXPECT_FALSE(reg.TryMarkCanceled(tok1));  // already canceled

    EXPECT_EQ(reg.Complete(tok1, -ECANCELED), &f);
    EXPECT_FALSE(reg.IsInFlight(tok1));
    EXPECT_FALSE(reg.TryMarkCanceled(tok1));  // already done

    EXPECT_EQ(reg.Release(tok1), -ECANCELED);
    EXPECT_FALSE(reg.IsInFlight(tok1));
    EXPECT_FALSE(reg.TryMarkCanceled(tok1));  // slot is idle

    // Re-acquiring slot 0 bumps generation: old token is stale.
    const OpToken tok2 = reg.Acquire(&f);
    EXPECT_EQ(OpRegistry::DecodeSlot(tok2), 0u);
    EXPECT_EQ(OpRegistry::DecodeGen(tok2), 1u);
    EXPECT_FALSE(reg.IsInFlight(tok1));       // stale ABA token
    EXPECT_FALSE(reg.TryMarkCanceled(tok1));  // stale ABA token
    EXPECT_TRUE(reg.IsInFlight(tok2));
    EXPECT_TRUE(reg.TryMarkCanceled(tok2));

    // Sentinels and out-of-range slots never match.
    EXPECT_FALSE(reg.IsInFlight(k_wakeup_sentinel));
    EXPECT_FALSE(reg.IsInFlight(k_fiber_cancel_sentinel));
    EXPECT_FALSE(reg.IsInFlight(OpRegistry::EncodeToken(0, 1)));
    EXPECT_FALSE(reg.TryMarkCanceled(k_wakeup_sentinel));
    EXPECT_FALSE(reg.TryMarkCanceled(k_fiber_cancel_sentinel));
    EXPECT_FALSE(reg.TryMarkCanceled(OpRegistry::EncodeToken(0, 1)));
}

TEST(OpRegistryTest, GenerationWraparoundNeverCollidesWithSentinels) {
    Fiber f{};
    OpRegistry reg(1);

    for (std::uint32_t i = 0; i < 65540; ++i) {
        const OpToken tok = reg.Acquire(&f);
        EXPECT_EQ(tok >> 48U, 0u);
        EXPECT_EQ(OpRegistry::DecodeSlot(tok), 0u);
        EXPECT_EQ(OpRegistry::DecodeGen(tok), static_cast<std::uint16_t>(i));
        EXPECT_NE(tok, k_wakeup_sentinel);
        EXPECT_NE(tok, k_fiber_cancel_sentinel);
        EXPECT_EQ(reg.Complete(tok, static_cast<std::int32_t>(i)), &f);
        EXPECT_EQ(reg.Release(tok), static_cast<std::int32_t>(i));
    }
}

TEST(OpRegistryDeathTest, InvalidCapacityTerminates) {
    GTEST_FLAG_SET(death_test_style, "threadsafe");

    EXPECT_DEATH((void)OpRegistry(0), "capacity");
    EXPECT_DEATH(
        (void)OpRegistry(static_cast<std::size_t>(std::numeric_limits<std::uint32_t>::max()) + 1),
        "capacity");

    OpRegistry reg(1);
    EXPECT_DEATH(reg.Init(1), "called twice");
}

#ifndef NDEBUG
TEST(OpRegistryDeathTest, AcquireChecksTerminate) {
    GTEST_FLAG_SET(death_test_style, "threadsafe");

    OpRegistry reg(1);
    EXPECT_DEATH((void)reg.Acquire(nullptr), "owner != nullptr");

    Fiber f{};
    const OpToken tok = reg.Acquire(&f);
    EXPECT_DEATH((void)reg.Acquire(&f), "!free_ids_.empty\\(\\)");
    EXPECT_EQ(reg.Complete(tok, 0), &f);
    EXPECT_EQ(reg.Release(tok), 0);
}

TEST(OpRegistryDeathTest, CompleteAndReleaseChecksTerminate) {
    GTEST_FLAG_SET(death_test_style, "threadsafe");

    Fiber f{};
    OpRegistry reg(1);

    // Complete/Release while idle.
    EXPECT_DEATH((void)reg.Complete(k_wakeup_sentinel, 0), "token >> 48U");
    EXPECT_DEATH((void)reg.Complete(OpRegistry::EncodeToken(0, 1), 0), "slot_id < ops_.size");
    EXPECT_DEATH((void)reg.Complete(OpRegistry::EncodeToken(0, 0), 0), "OpState::in_flight");
    EXPECT_DEATH((void)reg.Release(k_wakeup_sentinel), "token >> 48U");
    EXPECT_DEATH((void)reg.Release(OpRegistry::EncodeToken(0, 1)), "slot_id < ops_.size");
    EXPECT_DEATH((void)reg.Release(OpRegistry::EncodeToken(0, 0)), "OpState::done");

    // Release while in_flight, stale generation, and duplicate Complete/Release checks.
    const OpToken tok1 = reg.Acquire(&f);
    EXPECT_DEATH((void)reg.Release(tok1), "OpState::done");
    EXPECT_DEATH((void)reg.Complete(OpRegistry::EncodeToken(1, 0), 0),
                 "op.generation == DecodeGen");
    EXPECT_EQ(reg.Complete(tok1, 42), &f);
    EXPECT_DEATH((void)reg.Complete(tok1, 42), "OpState::in_flight");
    EXPECT_DEATH((void)reg.Release(OpRegistry::EncodeToken(1, 0)), "op.generation == DecodeGen");
    EXPECT_EQ(reg.Release(tok1), 42);
    EXPECT_DEATH((void)reg.Release(tok1), "op.generation == DecodeGen");
}
#endif
