#include "tinyio/detail/mpsc_queue.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

using tinyio::detail::MpscQueue;

TEST(MpscQueueTest, EmptyDequeueReturnsFalse) {
    MpscQueue<int> q(8);
    int out = -1;
    EXPECT_FALSE(q.TryDequeue(out));
    EXPECT_EQ(out, -1);

    std::array<int, 4> bulk{};
    EXPECT_EQ(q.TryDequeueBulk(bulk.data(), bulk.size()), 0u);
}

TEST(MpscQueueTest, FifoAndWrapAround) {
    MpscQueue<int> q(4);

    for (int lap = 0; lap < 8; ++lap) {
        for (int i = 0; i < 4; ++i) {
            EXPECT_TRUE(q.Enqueue(lap * 10 + i));
        }
        EXPECT_FALSE(q.Enqueue(999));

        for (int i = 0; i < 4; ++i) {
            int out = -1;
            ASSERT_TRUE(q.TryDequeue(out));
            EXPECT_EQ(out, lap * 10 + i);
        }
        int extra = -1;
        EXPECT_FALSE(q.TryDequeue(extra));
    }
}

TEST(MpscQueueTest, FullQueueRejectsAndPreservesPayload) {
    MpscQueue<std::unique_ptr<int>> q(16);

    for (int i = 0; i < 16; ++i) {
        auto ptr = std::make_unique<int>(i);
        EXPECT_TRUE(q.Enqueue(std::move(ptr)));
    }

    auto overflow = std::make_unique<int>(42);
    EXPECT_FALSE(q.Enqueue(std::move(overflow)));
    ASSERT_NE(overflow, nullptr);
    EXPECT_EQ(*overflow, 42);
}

TEST(MpscQueueTest, BulkDequeueDrainsUpToMaxCount) {
    MpscQueue<int> q(8);
    for (int i = 0; i < 6; ++i) {
        ASSERT_TRUE(q.Enqueue(int{i}));
    }

    std::array<int, 4> batch{};
    EXPECT_EQ(q.TryDequeueBulk(batch.data(), batch.size()), 4u);
    EXPECT_EQ(batch, (std::array{0, 1, 2, 3}));

    EXPECT_EQ(q.TryDequeueBulk(batch.data(), batch.size()), 2u);
    EXPECT_EQ(batch[0], 4);
    EXPECT_EQ(batch[1], 5);

    EXPECT_EQ(q.TryDequeueBulk(batch.data(), batch.size()), 0u);
}

TEST(MpscQueueTest, DestructorDestroysRemainingMoveOnlyItems) {
    int destroyed = 0;
    {
        MpscQueue<std::shared_ptr<int>> q(8);
        for (int i = 0; i < 5; ++i) {
            std::shared_ptr<int> item(new int(i), [&destroyed](int* p) {
                ++destroyed;
                delete p;
            });
            ASSERT_TRUE(q.Enqueue(std::move(item)));
        }
        std::shared_ptr<int> popped;
        ASSERT_TRUE(q.TryDequeue(popped));
        popped.reset();
        EXPECT_EQ(destroyed, 1);
    }
    EXPECT_EQ(destroyed, 5);
}

TEST(MpscQueueTest, MultiProducerStress) {
    constexpr std::size_t kProducers = 8;
    constexpr std::size_t kPerProducer = 2000;
    constexpr std::size_t kTotal = kProducers * kPerProducer;

    MpscQueue<std::uint64_t> q(256);
    std::atomic<bool> start{false};
    std::vector<std::thread> producers;
    producers.reserve(kProducers);

    for (std::size_t p = 0; p < kProducers; ++p) {
        producers.emplace_back([&, p] {
            while (!start.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            for (std::size_t i = 0; i < kPerProducer; ++i) {
                std::uint64_t val = (static_cast<std::uint64_t>(p) << 32U) | i;
                while (!q.Enqueue(std::move(val))) {
                    std::this_thread::yield();
                }
            }
        });
    }

    start.store(true, std::memory_order_release);

    std::vector<std::size_t> next_expected(kProducers, 0);
    std::size_t received = 0;
    std::array<std::uint64_t, 32> batch{};

    while (received < kTotal) {
        const std::size_t n = q.TryDequeueBulk(batch.data(), batch.size());
        if (n == 0) {
            std::this_thread::yield();
            continue;
        }
        for (std::size_t i = 0; i < n; ++i) {
            const auto p = static_cast<std::size_t>(batch[i] >> 32U);
            const auto seq = static_cast<std::size_t>(batch[i] & 0xFFFF'FFFFULL);
            ASSERT_LT(p, kProducers);
            EXPECT_EQ(seq, next_expected[p]);
            ++next_expected[p];
        }
        received += n;
    }

    for (auto& t : producers) {
        t.join();
    }

    for (std::size_t p = 0; p < kProducers; ++p) {
        EXPECT_EQ(next_expected[p], kPerProducer);
    }
}
