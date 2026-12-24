#include "tinyio-next/fiber_list.hpp"
#include "tinyio/check.hpp"

#include <cassert>

namespace tinyio::next {
    void FiberList::PushFront(Fiber* f) noexcept {
        TINYIO_CHECK(f != nullptr && f->next == nullptr) << "Only a detached fiber should be pushed to a new list";

        if (this->Empty()) {
            tail_ = f;
            tail_->next = f;
        } else {
            f->next = tail_->next;
            tail_->next = f;
        }

        ++size_;
    }

    void FiberList::PushBack(Fiber * f) noexcept {
        TINYIO_CHECK(f != nullptr && f->next == nullptr) << "Only a detached fiber should be pushed to a new list";

        if (this->Empty()) {
            tail_ = f;
            tail_->next = f;
        } else {
            f->next = tail_->next;
            tail_->next = f;
            tail_ = f;
        }

        ++size_;
    }

    Fiber* FiberList::PopFront() noexcept {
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
    }

}  // namespace tinyio::next
