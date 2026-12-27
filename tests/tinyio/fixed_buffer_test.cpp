#include "tinyio/fixed_buffer.hpp"

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string_view>
#include <utility>

#include <gtest/gtest.h>

#include "tinyio/runtime.hpp"

using namespace tinyio;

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

TEST(FixedBufferTest, ReadAndWriteAtBufferOffset) {
    UniqueFd fd{::memfd_create("fixed_buf_off", MFD_CLOEXEC)};
    ASSERT_TRUE(fd.Valid());

    Runtime rt(UringID{0}, {.max_fibers = 4,
                            .ring_cfg = {.sq_entries = 64},
                            .buffer_pools = BufferPoolConfig{}.Set(SizeClass::K4, 2)});

    ASSERT_TRUE(rt.Spawn([&] {
        auto src = rt.GetBuffer(SizeClass::K4);
        auto dst = rt.GetBuffer(SizeClass::K4);
        ASSERT_TRUE(src && dst);

        std::memset(src->Data(), 'x', src->Size());
        std::memset(dst->Data(), '.', dst->Size());

        constexpr std::string_view k_msg = "hello world!";
        constexpr unsigned k_src_off = 4096U - static_cast<unsigned>(k_msg.size());
        std::memcpy(src->Data() + k_src_off, k_msg.data(), k_msg.size());

        // Write from two sub-slices reaching the exact end of `src`.
        auto w1 = rt.Write(fd, *src, 6U, 0, k_src_off);
        ASSERT_TRUE(w1.has_value());
        EXPECT_EQ(*w1, 6U);

        auto w2 = rt.Write(fd, *src, 6U, 6, k_src_off + 6U);
        ASSERT_TRUE(w2.has_value());
        EXPECT_EQ(*w2, 6U);

        // Read back into the middle of `dst` in two chunks; surrounding bytes stay untouched.
        constexpr unsigned k_dst_off = 128U;
        auto r1 = rt.Read(fd, *dst, 5U, 0, k_dst_off);
        ASSERT_TRUE(r1.has_value());
        EXPECT_EQ(*r1, 5U);

        auto r2 = rt.Read(fd, *dst, 7U, 5, k_dst_off + 5U);
        ASSERT_TRUE(r2.has_value());
        EXPECT_EQ(*r2, 7U);

        EXPECT_EQ(
            std::string_view(reinterpret_cast<const char*>(dst->Data() + k_dst_off), k_msg.size()),
            k_msg);
        EXPECT_EQ(dst->Data()[k_dst_off - 1U], std::byte{'.'});
        EXPECT_EQ(dst->Data()[k_dst_off + k_msg.size()], std::byte{'.'});
    }));

    rt.Run({});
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

#ifndef NDEBUG
TEST(FixedBufferDeathTest, BufferOffsetOutOfBoundsAborts) {
    EXPECT_DEATH(
        {
            Runtime rt(UringID{0}, {.max_fibers = 4,
                                    .ring_cfg = {.sq_entries = 64},
                                    .buffer_pools = BufferPoolConfig{}.Set(SizeClass::K4, 1)});
            (void)rt.Spawn([&] {
                UniqueFd fd{::memfd_create("death", MFD_CLOEXEC)};
                auto buf = rt.GetBuffer(SizeClass::K4);
                (void)rt.Write(fd, *buf, 2U, 0, buf->Size() - 1U);
            });
            rt.Run({});
        },
        "buf_off \\+ len exceeds FixedBuffer slot size");
}

TEST(FixedBufferDeathTest, EmptyOrForeignBufferAborts) {
    EXPECT_DEATH(
        {
            Runtime rt(UringID{0}, {.max_fibers = 4, .ring_cfg = {.sq_entries = 64}});
            (void)rt.Spawn([&] {
                UniqueFd fd{::memfd_create("death_empty", MFD_CLOEXEC)};
                FixedBuffer empty;
                (void)rt.Write(fd, empty, 0U, 0);
            });
            rt.Run({});
        },
        "FixedBuffer is empty or belongs to another Runtime");
}
#endif
