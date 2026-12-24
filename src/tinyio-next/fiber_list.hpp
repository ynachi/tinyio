#pragma once
// Singly linked list through Fiber::next; never allocates.
// Ready queue: PushBack + PopFront (FIFO). Fiber Pool: PushFront + PopFront (LIFO).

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

    Fiber* PopFront() noexcept;

    bool Empty() const noexcept { return tail_ == nullptr; }
    std::size_t Size() const noexcept { return size_; }
};

}  // namespace tinyio::next
