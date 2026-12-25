#pragma once
// Step 2. One mmap cut into equal slots, each with a guard at its low end:
//
//   low                                              high
//   [guard|   stack 0   ][guard|   stack 1   ] ...
//
// Requires Linux 6.13+
// It only owns memory. Which stacks are free is the Runtime's business.

#include <cstddef>

#include "tinyio-next/stack.hpp"

namespace tinyio::next {

class StackArena {
public:
    // stack_size is rounded up to whole pages; the guard comes on top of it.
    // Throws std::system_error if the kernel refuses the mapping.
    StackArena(std::size_t count, std::size_t stack_size);
    ~StackArena();

    StackArena(const StackArena&) = delete;
    StackArena& operator=(const StackArena&) = delete;
    StackArena(StackArena&&) = delete;
    StackArena& operator=(StackArena&&) = delete;

    Stack operator[](std::size_t i) const noexcept;

private:
    std::size_t count_;
    std::size_t stack_size_;
    std::size_t slot_size_;  // guard + stack
    std::byte* base_;
};

}  // namespace tinyio::next
