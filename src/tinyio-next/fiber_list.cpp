#include "tinyio-next/fiber_list.hpp"
#include <cassert>
#include <print>

namespace tinyio::next {
    void FiberList::PushFront(Fiber* f) noexcept {
        assert(f != nullptr && f->next == nullptr && "Only a detached fiber should be pushed to a new list");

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
        assert(f != nullptr && f->next == nullptr && "Only a detached fiber should be pushed to a new list");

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
            std::println("BEFORE: box &tail_={} holds {} | box &front={} holds {}",
                         static_cast<const void*>(&tail_), static_cast<const void*>(tail_),
                         static_cast<const void*>(&front), static_cast<const void*>(front));

            tail_ = nullptr;

            std::println("AFTER:  box &tail_={} holds {} | box &front={} holds {}",
                         static_cast<const void*>(&tail_), static_cast<const void*>(tail_),
                         static_cast<const void*>(&front), static_cast<const void*>(front));
        } else {
            tail_->next = front->next;
        }

        front->next = nullptr;
        --size_;

        return front;
    }


}  // namespace tinyio::next
