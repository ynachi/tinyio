#include "tinyio-next/fixed_buffer.hpp"

#include <cstdint>
#include <optional>
#include <utility>

#include <gtest/gtest.h>

#include "tinyio-next/runtime.hpp"

using namespace tinyio::next;

static_assert(SizeClassFor(0) == std::nullopt);
static_assert(SizeClassFor(1) == SizeClass::K4);
static_assert(SizeClassFor(4096) == SizeClass::K4);
static_assert(SizeClassFor(4097) == SizeClass::K16);
static_assert(SizeClassFor(1U << 20) == SizeClass::M1);
static_assert(SizeClassFor((1U << 20) + 1) == std::nullopt);

TEST(FixedBufferTest, LifoAcquireAndMoveRelease) {
    Runtime rt(UringID{0}, {.max_fibers = 4,
                            .ring_cfg = {.sq_entries = 64},
                            .buffer_pools = BufferPoolConfig{}.Set(SizeClass::K4, 2)});

    EXPECT_FALSE(rt.GetBuffer(SizeClass::K16).has_value());  // unconfigured class

    auto a = rt.GetBuffer(SizeClass::K4);
    auto b = rt.GetBuffer(SizeClass::K4);
    ASSERT_TRUE(a && b);
    EXPECT_FALSE(rt.GetBuffer(SizeClass::K4).has_value());

    std::byte* const a_ptr = a->Data();
    std::byte* const b_ptr = b->Data();
    a.reset();
    b.reset();

    // LIFO: last released comes back first.
    auto first = rt.GetBuffer(SizeClass::K4);
    auto second = rt.GetBuffer(SizeClass::K4);
    EXPECT_EQ(first->Data(), b_ptr);
    EXPECT_EQ(second->Data(), a_ptr);

    // Move-assignment releases `first`'s slot back to the pool.
    *first = std::move(*second);
    EXPECT_TRUE(second->Empty());
    EXPECT_TRUE(rt.GetBuffer(SizeClass::K4).has_value());
}

TEST(FixedBufferTest, ArenaLayoutAndTwoMiBAlignment) {
    Runtime rt(UringID{0},
               {.max_fibers = 4,
                .ring_cfg = {.sq_entries = 64},
                .buffer_pools = BufferPoolConfig{}.Set(SizeClass::K4, 2).Set(SizeClass::K64, 1)});

    auto big = rt.GetBuffer(SizeClass::K64);
    auto s0 = rt.GetBuffer(SizeClass::K4);
    auto s1 = rt.GetBuffer(SizeClass::K4);
    ASSERT_TRUE(big && s0 && s1);

    // Largest class sits at the 2 MiB-aligned base; smaller classes follow with no padding.
    constexpr std::uintptr_t k_2m_mask = (std::uintptr_t{2} << 20) - 1;
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(big->Data()) & k_2m_mask, 0U);
    EXPECT_EQ(s0->Data() - big->Data(), static_cast<std::ptrdiff_t>(ClassBytes(SizeClass::K64)));
    EXPECT_EQ(s1->Data() - s0->Data(), static_cast<std::ptrdiff_t>(ClassBytes(SizeClass::K4)));
}

TEST(FixedBufferDeathTest, LeakedBufferAborts) {
    EXPECT_DEATH(
        {
            FixedBuffer leaked;
            Runtime rt(UringID{0},
                       {.max_fibers = 4, .buffer_pools = BufferPoolConfig{}.Set(SizeClass::K4, 1)});
            leaked = *rt.GetBuffer(SizeClass::K4);
        },
        "outlive their Runtime");
}
