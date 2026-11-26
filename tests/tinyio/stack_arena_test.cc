#include <unistd.h>

#include <csignal>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <limits>
#include <set>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "tinyio/detail/sanitizer_hooks.hpp"
#include "tinyio/detail/stack.hpp"

namespace {

using tinyio::detail::stack::Stack;
using tinyio::detail::stack::StackArena;

std::size_t CountVmas() {
    std::ifstream maps("/proc/self/maps");
    std::size_t count = 0;
    std::string line;
    while (std::getline(maps, line)) {
        ++count;
    }
    return count;
}

}  // namespace

TEST(StackArenaTest, AllocatesSingleVmaPerSlabWithGuardPages) {
    StackArena arena(16 * 1024, 4096, 128);
    std::vector<Stack> allocated;
    allocated.reserve(512);

    const std::size_t vmas_before = CountVmas();
    for (int i = 0; i < 512; ++i) {
        auto res = arena.Allocate();
        ASSERT_TRUE(res.has_value()) << "allocation " << i << " failed";
        EXPECT_EQ(reinterpret_cast<std::uintptr_t>(res->high) % 64U, 0U);
        EXPECT_GE(res->usable_size, 16U * 1024U);
        allocated.push_back(*res);
    }
    const std::size_t vmas_after = CountVmas();

    EXPECT_EQ(arena.SlabCount(), 1u);
    EXPECT_EQ(arena.ActiveSlots(), 512u);
    // 512 guarded stacks inside 1 slab must not split VMAs via mprotect (which
    // would add ~1024 VMAs instead of a handful from the slab + runtime heaps).
    EXPECT_LE(vmas_after - vmas_before, 16u);

    // Every slot's low address must be strictly disjoint.
    std::set<std::byte*> lows;
    for (const auto& s : allocated) {
        EXPECT_TRUE(lows.insert(s.low).second);
    }

    for (auto& s : allocated) {
        arena.Deallocate(s);
    }
    EXPECT_EQ(arena.ActiveSlots(), 0u);
}

TEST(StackArenaTest, SlabReclamationUnmapsEmptySlabs) {
    // 128 KiB stacks (136 KiB stride with header and guard): 256 slots per
    // ~34 MiB slab, so 600 allocations span 3 slabs.
    StackArena arena(128 * 1024, 4096, 128);
    std::vector<Stack> allocated;
    allocated.reserve(600);

    for (int i = 0; i < 600; ++i) {
        auto res = arena.Allocate();
        ASSERT_TRUE(res.has_value());
        allocated.push_back(*res);
    }
    EXPECT_GE(arena.SlabCount(), 3u);
    EXPECT_EQ(arena.ActiveSlots(), 600u);

    for (auto& s : allocated) {
        arena.Deallocate(s);
    }
    EXPECT_EQ(arena.ActiveSlots(), 0u);
    // Exactly 1 warm empty slab is retained; extra empty slabs are unmapped.
    EXPECT_EQ(arena.SlabCount(), 1u);
}

TEST(StackArenaTest, UsableSizeIsAtLeastTheRequest) {
    // The header goes on top of the usable stack, never inside it.
    constexpr std::size_t k_header = 512;
    const auto page = static_cast<std::size_t>(::sysconf(_SC_PAGESIZE));
    for (const std::size_t requested :
         {std::size_t{1}, std::size_t{16 * 1024 - 1}, std::size_t{16 * 1024},
          std::size_t{16 * 1024 + 1}, std::size_t{100'000}, std::size_t{1} << 20U}) {
        StackArena arena(requested, 4096, k_header);
        EXPECT_GE(arena.UsableSize(), requested) << "requested " << requested;
        EXPECT_EQ(arena.UsableAllocSize() % page, 0U) << "requested " << requested;
        EXPECT_EQ(arena.UsableAllocSize() - arena.UsableSize(), k_header);

        auto s = arena.Allocate();
        ASSERT_TRUE(s.has_value());
        EXPECT_GE(static_cast<std::size_t>(s->high - s->low), requested);
        EXPECT_EQ(static_cast<std::size_t>(s->high - s->low), s->usable_size);
        arena.Deallocate(*s);
    }
}

TEST(StackArenaTest, SizesValidRejectsOverflowingSizes) {
    constexpr std::size_t k_max = std::numeric_limits<std::size_t>::max();
    EXPECT_TRUE(StackArena::SizesValid(std::size_t{1} << 20U, 4096, 512));
    EXPECT_TRUE(StackArena::SizesValid(0, 0, 0));
    EXPECT_FALSE(StackArena::SizesValid(k_max, 4096, 512));
    EXPECT_FALSE(StackArena::SizesValid(k_max - 4095, 4096, 512));
    EXPECT_FALSE(StackArena::SizesValid(std::size_t{1} << 20U, k_max, 512));
    EXPECT_FALSE(StackArena::SizesValid(std::size_t{1} << 20U, 4096, k_max));
}

TEST(StackArenaTest, UnguardedArenaAllocatesAndReclaims) {
    StackArena arena(16 * 1024, 0, 128);
    auto s = arena.Allocate();
    ASSERT_TRUE(s.has_value());
    EXPECT_EQ(s->mapping, s->low);
    EXPECT_EQ(arena.ActiveSlots(), 1u);

    arena.Deallocate(*s);
    EXPECT_EQ(arena.ActiveSlots(), 0u);
}

TEST(StackArenaDeathTest, GuardPageOverflowTriggersSegv) {
    const auto touch_guard = [] {
        StackArena arena(16 * 1024, 4096, 128);
        auto s = arena.Allocate();
        if (!s) {
            std::abort();
        }
        volatile std::byte* guard_byte = s->low - 1;
        *guard_byte = std::byte{0x42};
        arena.Deallocate(*s);
    };

#if TINYIO_ASAN_ENABLED || TINYIO_TSAN_ENABLED
    EXPECT_DEATH(touch_guard(), "SEGV");
#else
    EXPECT_EXIT(touch_guard(), ::testing::KilledBySignal(SIGSEGV), "");
#endif
}
