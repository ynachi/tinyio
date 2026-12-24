#include "tinyio-next/fiber_list.hpp"

#include <gtest/gtest.h>

using namespace tinyio::next;

TEST(FiberListTest, PopEmptyFromReturnNull) {
    Fiber a{};
    FiberList list;
    ASSERT_TRUE(list.Empty());

    list.PushBack(&a);
    ASSERT_EQ(list.Size(), 1);
    ASSERT_FALSE(list.Empty());

    Fiber* popped = list.PopFront();
    ASSERT_NE(popped, nullptr);

    Fiber* popped_when_empty = list.PopFront();
    ASSERT_EQ(popped_when_empty, nullptr);
}

TEST(FiberListTest, CannotPushDetachedFiber) {
    Fiber a{};
    Fiber b{};
    FiberList list;

    list.PushBack(&a);
    EXPECT_DEATH(list.PushBack(&a), "Only a detached fiber should be pushed");

    b.next = &a;
    EXPECT_DEATH(list.PushBack(&b), "Only a detached fiber should be pushed");
}

TEST(FiberListTest, SizeIsCorrect) {
    Fiber a{};
    Fiber b{};
    FiberList list;

    list.PushBack(&a);
    list.PushBack(&b);
    ASSERT_EQ(list.Size(), 2);

    list.PopFront();
    list.PopFront();
    ASSERT_TRUE(list.Empty());

    list.PopFront();
    ASSERT_TRUE(list.Empty());
}


TEST(FiberListTest, PushBackIsFifo) {
    Fiber a{};
    Fiber b{};
    Fiber c{};
    Fiber d{};
    FiberList list;

    list.PushBack(&a);
    list.PushBack(&b);
    list.PushBack(&c);

    ASSERT_EQ(list.PopFront(), &a);
    list.PushBack(&d);

    ASSERT_EQ(list.PopFront(), &b);
    ASSERT_EQ(list.PopFront(), &c);
    ASSERT_EQ(list.PopFront(), &d);
    ASSERT_TRUE(list.Empty());
    ASSERT_EQ(list.PopFront(), nullptr);
}

TEST(FiberListTest, PushFrontIsLifo) {
    Fiber a{};
    Fiber b{};
    Fiber c{};
    Fiber d{};
    FiberList list;

    list.PushFront(&a);
    list.PushFront(&b);
    list.PushFront(&c);

    ASSERT_EQ(list.PopFront(), &c);
    list.PushFront(&d);

    ASSERT_EQ(list.PopFront(), &d);
    ASSERT_EQ(list.PopFront(), &b);
    ASSERT_EQ(list.PopFront(), &a);
    ASSERT_TRUE(list.Empty());
    ASSERT_EQ(list.PopFront(), nullptr);
}

TEST(FiberListTest, ReusableAfterEmpty) {
    Fiber a{};
    Fiber b{};
    Fiber c{};
    FiberList list;

    list.PushBack(&a);
    list.PushBack(&b);
    ASSERT_EQ(list.PopFront(), &a);
    ASSERT_EQ(list.PopFront(), &b);
    ASSERT_TRUE(list.Empty());
    ASSERT_EQ(list.Size(), 0);

    // Popped fibers must be detached and the empty list reusable with either push.
    list.PushFront(&b);
    list.PushFront(&a);
    list.PushBack(&c);
    ASSERT_EQ(list.Size(), 3);
    ASSERT_EQ(list.PopFront(), &a);
    ASSERT_EQ(list.PopFront(), &b);
    ASSERT_EQ(list.PopFront(), &c);
    ASSERT_TRUE(list.Empty());
    ASSERT_EQ(list.Size(), 0);
}
