#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "tinyio/runtime/fiber_sync.hpp"
#include "tinyio/runtime/runtime.hpp"

using namespace tinyio;

static_assert(sizeof(tinyio::detail::Op) == 16);
static_assert(offsetof(tinyio::detail::fiber::Fiber, timer_slot) +
                  sizeof(tinyio::detail::fiber::Fiber::timer_slot) <=
              64);
static_assert(offsetof(tinyio::detail::fiber::Fiber, task_ptr) +
                  sizeof(tinyio::detail::fiber::Fiber::task_ptr) ==
              64);
static_assert(offsetof(tinyio::detail::fiber::Fiber, active_tokens) == 64);
static_assert(offsetof(tinyio::detail::fiber::Fiber, timer_prev) >= 64);
static_assert(sizeof(tinyio::IO) < 2048);

namespace tinyio {
class FiberTest : public ::testing::Test {
protected:
    IoOptions opts_;
    IO io_{0, opts_};

    /// True when @p addr points into the stack of the fiber running on the
    /// calling thread.
    static bool OnFiberStack(IO& rt, const void* addr) {
        const auto* self = detail::SchedulerAccess::RunningFiber(rt);
        if (self == nullptr) {
            return false;
        }
        const auto value = reinterpret_cast<std::uintptr_t>(addr);
        const auto low = reinterpret_cast<std::uintptr_t>(self->stack.low);
        const auto high = reinterpret_cast<std::uintptr_t>(self->stack.high);
        return value >= low && value < high;
    }
};
}  // namespace tinyio

TEST_F(FiberTest, SpawnAndComplete) {
    bool done = false;

    const auto res = io_.Spawn([&done](IO&) noexcept { done = true; });

    ASSERT_TRUE(res.has_value()) << "spawning one fiber failed";
    io_.RunUntilDone();

    EXPECT_TRUE(done);
}

TEST_F(FiberTest, SpawnManySequential) {
    int count = 0;

    for (int i = 0; i < 1000; ++i) {
        auto res = io_.Spawn([&count](IO&) noexcept { count++; });
        ASSERT_TRUE(res.has_value());
        io_.RunUntilDone();
    }

    EXPECT_EQ(count, 1000);
}

TEST_F(FiberTest, YieldRoundRobin) {
    std::vector<int> exec_order;

    for (int i = 1; i <= 3; ++i) {
        auto res = io_.Spawn([i, &exec_order](IO& rt) noexcept {
            for (int j = 0; j < 3; ++j) {
                exec_order.push_back(i);
                auto yres = rt.Yield();
                if (!yres) {
                    break;
                }
            }
        });
        ASSERT_TRUE(res.has_value());
    }

    io_.RunUntilDone();

    const std::vector expected = {1, 2, 3, 1, 2, 3, 1, 2, 3};
    EXPECT_EQ(exec_order, expected);
}

TEST_F(FiberTest, NestedSpawn) {
    bool outer_done = false;
    bool inner_done = false;

    const auto res = io_.Spawn([&outer_done, &inner_done](IO& rt) noexcept {
        const auto inner_res = rt.Spawn([&inner_done](IO&) noexcept { inner_done = true; });
        EXPECT_TRUE(inner_res.has_value());
        outer_done = true;
    });

    ASSERT_TRUE(res.has_value());
    io_.RunUntilDone();

    EXPECT_TRUE(outer_done);
    EXPECT_TRUE(inner_done);
}

namespace {
struct DropCounter {
    int* drops = nullptr;
    explicit DropCounter(int* d) noexcept : drops(d) {}
    DropCounter(DropCounter&& other) noexcept : drops(other.drops) { other.drops = nullptr; }
    DropCounter& operator=(DropCounter&&) = delete;
    DropCounter(const DropCounter&) = delete;
    DropCounter& operator=(const DropCounter&) = delete;
    ~DropCounter() {
        if (drops != nullptr) {
            ++(*drops);
        }
    }
};
}  // namespace

TEST_F(FiberTest, LargeCaptureLivesOnFiberStackAndDestroysCleanly) {
    std::array<std::uint64_t, 32> payload{};
    for (std::size_t i = 0; i < payload.size(); ++i) {
        payload[i] = i + 100U;
    }

    int drops = 0;
    std::uint64_t observed_sum = 0;
    bool on_fiber_stack = false;

    auto res = io_.Spawn(
        [payload, tracker = DropCounter(&drops), &observed_sum, &on_fiber_stack](IO& rt) noexcept {
            (void)tracker;
            on_fiber_stack = FiberTest::OnFiberStack(rt, &payload);
            for (const auto v : payload) {
                observed_sum += v;
            }
        });
    ASSERT_TRUE(res.has_value());
    EXPECT_EQ(drops, 0);

    io_.RunUntilDone();

    EXPECT_TRUE(on_fiber_stack);
    EXPECT_EQ(observed_sum, 32U * 100U + (31U * 32U) / 2U);
    EXPECT_EQ(drops, 1);
}

TEST(FiberTeardownTest, UnstartedFiberDestroysStackPlacedCallable) {
    int drops = 0;
    {
        IO io{0, IoOptions{}};
        std::array<std::uint64_t, 32> payload{};
        payload.fill(42U);
        auto res = io.Spawn([payload, tracker = DropCounter(&drops)](IO&) noexcept {
            (void)payload;
            (void)tracker;
        });
        ASSERT_TRUE(res.has_value());
        EXPECT_EQ(drops, 0);
    }
    EXPECT_EQ(drops, 1);
}

namespace {

std::size_t CountProcessVmas() {
    std::ifstream maps("/proc/self/maps");
    std::size_t count = 0;
    std::string line;
    while (std::getline(maps, line)) {
        ++count;
    }
    return count;
}

}  // namespace

TEST(FiberArenaTest, SpawnManyConcurrentGuardedFibersMinimalVmas) {
#if TINYIO_ASAN_ENABLED || TINYIO_TSAN_ENABLED
    constexpr std::size_t k_fibers = 2000;
#else
    constexpr std::size_t k_fibers = 50000;
#endif
    IoOptions opts;
    opts.stack_size = 16 * 1024;
    opts.guard_size = 4096;
    opts.max_idle_fibers = 256;
    IO io{0, opts};

    const std::size_t vmas_before = CountProcessVmas();

    Latch gate(io, 1);
    std::size_t completed = 0;
    for (std::size_t i = 0; i < k_fibers; ++i) {
        auto res = io.Spawn([&](IO&) noexcept {
            gate.Wait();
            ++completed;
        });
        ASSERT_TRUE(res.has_value()) << "failed spawning fiber " << i;
    }

    const std::size_t vmas_after_spawn = CountProcessVmas();
    EXPECT_LT(vmas_after_spawn - vmas_before, 200u);

    auto releaser = io.Spawn([&](IO& rt) noexcept {
        for (std::size_t i = 0; i < (k_fibers / opts.batch_max_size) + 4; ++i) {
            (void)rt.Yield();
        }
        gate.CountDown();
    });
    ASSERT_TRUE(releaser.has_value());

    io.RunUntilDone();
    EXPECT_EQ(completed, k_fibers);
}

TEST(FiberArenaTest, SpawnWithStackSupportsCustomStackSize) {
    IoOptions opts;
    opts.stack_size = 16 * 1024;
    IO io{0, opts};

    std::size_t observed_usable = 0;
    std::byte checksum{0};

    auto res = io.SpawnWithStack(512 * 1024, [&](IO& rt) noexcept {
        const auto* self = detail::SchedulerAccess::RunningFiber(rt);
        ASSERT_NE(self, nullptr);
        observed_usable = self->stack.usable_size;

        std::array<std::byte, 128 * 1024> big_frame{};
        volatile std::byte* sink = big_frame.data();
        sink[0] = std::byte{0x11};
        sink[big_frame.size() - 1] = std::byte{0x22};
        checksum = static_cast<std::byte>(static_cast<unsigned char>(sink[0]) ^
                                          static_cast<unsigned char>(sink[big_frame.size() - 1]));
    });
    ASSERT_TRUE(res.has_value());

    io.RunUntilDone();
    EXPECT_GE(observed_usable, 512U * 1024U);
    EXPECT_EQ(checksum, std::byte{0x33});
}

TEST(FiberArenaTest, SpawnGetsAtLeastTheConfiguredStackSize) {
    // The embedded Fiber sits above the stack; it must not shrink it.
    IoOptions opts;
    opts.stack_size = 16 * 1024;
    IO io{0, opts};

    std::size_t usable = 0;
    std::size_t span = 0;
    ASSERT_TRUE(io.Spawn([&](IO& rt) noexcept {
                      const auto* self = detail::SchedulerAccess::RunningFiber(rt);
                      usable = self->stack.usable_size;
                      span = static_cast<std::size_t>(self->stack.high - self->stack.low);
                  }).has_value());
    io.RunUntilDone();

    EXPECT_GE(usable, opts.stack_size);
    EXPECT_EQ(span, usable);
}

TEST(FiberArenaTest, SpawnWithStackRejectsOversizedStack) {
    IO io{0, IoOptions{}};
    auto res = io.SpawnWithStack(std::numeric_limits<std::size_t>::max(), [](IO&) noexcept {});
    ASSERT_FALSE(res.has_value());
    EXPECT_EQ(res.error().Value(), EINVAL);

    // The runtime is still usable afterwards.
    bool ran = false;
    ASSERT_TRUE(io.Spawn([&](IO&) noexcept { ran = true; }).has_value());
    io.RunUntilDone();
    EXPECT_TRUE(ran);
}

TEST(FiberArenaTest, ConstructorRejectsOversizedStackOptions) {
    IoOptions huge_stack;
    huge_stack.stack_size = std::numeric_limits<std::size_t>::max();
    EXPECT_THROW({ IO io(0, huge_stack); }, std::invalid_argument);

    IoOptions huge_guard;
    huge_guard.guard_size = std::numeric_limits<std::size_t>::max();
    EXPECT_THROW({ IO io(0, huge_guard); }, std::invalid_argument);
}

TEST(FiberArenaTest, SpikeAndDrainReclaimsExtraSlabs) {
    IoOptions opts;
    opts.stack_size = 16 * 1024;
    opts.guard_size = 4096;
    opts.max_idle_fibers = 0;
    IO io{0, opts};

    // 16 KiB stack + Fiber header -> 20 KiB slot, + 4 KiB guard = 24 KiB
    // stride -> 1365 slots per 32 MiB slab. 3500 concurrent fibers span
    // >= 3 slabs; after draining, extra slabs unmap.
    constexpr std::size_t k_spike = 3500;
    std::size_t peak_slabs = 0;
    std::size_t completed = 0;

    Latch gate(io, 1);
    for (std::size_t i = 0; i < k_spike; ++i) {
        ASSERT_TRUE(io.Spawn([&](IO&) noexcept {
                          gate.Wait();
                          ++completed;
                      }).has_value());
    }
    peak_slabs = detail::SchedulerAccess::DefaultStackSlabCount(io);
    EXPECT_GE(peak_slabs, 3u);

    ASSERT_TRUE(io.Spawn([&](IO&) noexcept { gate.CountDown(); }).has_value());
    io.RunUntilDone();

    EXPECT_EQ(completed, k_spike);
    EXPECT_EQ(detail::SchedulerAccess::DefaultStackSlabCount(io), 1u);
}
