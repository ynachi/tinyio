#include "tinyio-next/fiber_list.hpp"

#include <gtest/gtest.h>

using namespace tinyio::next;

TEST(FiberListTest, EasyOne) {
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

TEST(FiberListTest, CheckInvariants) {
    Fiber a{};
    Fiber b{};
    FiberList list;

    list.PushBack(&a);
    EXPECT_DEATH(list.PushBack(&a), "Only a detached fiber should be pushed");

    b.next = &a;
    EXPECT_DEATH(list.PushBack(&b), "Only a detached fiber should be pushed");
}

TEST(FiberListTest, PushMany) {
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
