#pragma once
// Singly linked list through Fiber::next; never allocates.
// Ready queue: PushBack + PopFront (FIFO). Fiber Pool: PushFront + PopFront (LIFO).

#include <cstddef>

#include "tinyio/check.hpp"

#include "tinyio-next/fiber.hpp"

namespace tinyio::next {

class FiberList {
    Fiber* tail_{nullptr};  // circular: tail_->next is the head
    std::size_t size_{0};

public:
    FiberList() = default;
    FiberList(const FiberList&) = delete;
    FiberList& operator=(const FiberList&) = delete;
    FiberList(FiberList&&) = delete;
    FiberList& operator=(FiberList&&) = delete;

    void PushBack(Fiber* f) noexcept {
        TINYIO_CHECK(f != nullptr && f->next == nullptr)
            << "Only a detached fiber should be pushed to a new list";

        PushFront(f);
        tail_ = f;
    }

    void PushFront(Fiber* f) noexcept {
        TINYIO_CHECK(f != nullptr && f->next == nullptr)
            << "Only a detached fiber should be pushed to a new list";

        if (this->Empty()) {
            tail_ = f;
            tail_->next = f;
        } else {
            f->next = tail_->next;
            tail_->next = f;
        }

        ++size_;
    }

    Fiber* PopFront() noexcept {
        if (this->Empty()) {
            return nullptr;
        }

        Fiber* front = tail_->next;
        if (front == tail_) {
            tail_ = nullptr;
        } else {
            tail_->next = front->next;
        }

        front->next = nullptr;
        --size_;

        return front;
    };

    bool Empty() const noexcept { return tail_ == nullptr; }
    std::size_t Size() const noexcept { return size_; }
};

}  // namespace tinyio::next
