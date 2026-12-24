#include "tinyio-next/stack_arena.hpp"

#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <cassert>
#include <cerrno>
#include <system_error>

namespace tinyio::next {

namespace {

// -fstack-clash-protection only works if no two probes can straddle the guard.
// GCC on AArch64 probes every 64 KiB by default, so one 4 KiB page is too small.
#if defined(__aarch64__)
constexpr std::size_t min_guard = 64 * 1024;
#else
constexpr std::size_t min_guard = 4 * 1024;
#endif

}  // namespace

StackArena::StackArena(std::size_t count, std::size_t stack_size) : count_(count) {
    const auto page = static_cast<std::size_t>(sysconf(_SC_PAGESIZE));
    const std::size_t guard = std::max(page, min_guard);  // both powers of two
    stack_size_ = (stack_size + page - 1) / page * page;
    slot_size_ = guard + stack_size_;

    // Reserves addresses only; RAM arrives page by page on first touch.
    void* p = mmap(nullptr, count_ * slot_size_, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_STACK, -1, 0);
    if (p == MAP_FAILED) {
        throw std::system_error(errno, std::generic_category(), "mmap stacks");
    }
    base_ = static_cast<std::byte*>(p);

    for (std::size_t i = 0; i < count_; ++i) {
        if (madvise(base_ + i * slot_size_, guard, MADV_GUARD_INSTALL) != 0) {
            const int err = errno;  // EINVAL: old kernel
            munmap(base_, count_ * slot_size_);
            throw std::system_error(err, std::generic_category(), "madvise guard");
        }
    }
}

StackArena::~StackArena() { munmap(base_, count_ * slot_size_); }

Stack StackArena::operator[](std::size_t i) const noexcept {
    assert(i < count_);
    std::byte* slot_end = base_ + (i + 1) * slot_size_;
    return {.bottom = slot_end - stack_size_, .size = stack_size_};
}

}  // namespace tinyio::next
