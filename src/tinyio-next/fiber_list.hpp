#pragma once
// Step 4. YOURS. Singly linked list through Fiber::next; never allocates.
// Ready queue: push_back + pop_front (FIFO). Pool: push_front + pop_front (LIFO).

#include "fiber.hpp"
#include "todo.hpp"

#include <cstddef>

namespace tinyio::next {

class FiberList {
public:
    void push_back(Fiber*) { todo("FiberList::push_back"); }
    void push_front(Fiber*) { todo("FiberList::push_front"); }

    // nullptr when empty.
    Fiber* pop_front() { todo("FiberList::pop_front"); }

    bool        empty() const { todo("FiberList::empty"); }
    std::size_t size() const { todo("FiberList::size"); }
};

}  // namespace tinyio::next
