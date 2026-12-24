#include "tinyio-next/fiber_list.hpp"
#include <print>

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

TEST(FiberListTest, InsertMany) {
    Fiber a{};
    Fiber b{};
    FiberList list;

    list.PushBack(&a);
    list.PushBack(&a);

    Fiber* popped = list.PopFront();
    ASSERT_NE(popped, nullptr);

    Fiber* popped_when_empty = list.PopFront();
    ASSERT_EQ(popped_when_empty, nullptr);

}
