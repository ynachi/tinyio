#pragma once
// Step 4. YOURS. Singly linked list through Fiber::next; never allocates.
// Ready queue: push_back + pop_front (FIFO). Pool: push_front + pop_front (LIFO).

#include <cstddef>

#include "tinyio-next/fiber.hpp"

namespace tinyio::next {

class FiberList {
    Fiber* tail_{nullptr};
    std::size_t size_{0};

public:
    FiberList() = default;
    FiberList(const FiberList&) = delete;
    FiberList& operator=(const FiberList&) = delete;

    void PushBack(Fiber*) noexcept;

    void PushFront(Fiber*) noexcept;

    // nullptr when empty.
    Fiber* PopFront() noexcept;

    bool Empty() const noexcept { return tail_ == nullptr; }
    std::size_t Size() const noexcept { return size_; }
};

}  // namespace tinyio::next
