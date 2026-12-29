#include "tinyio/stack_arena.hpp"

#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <system_error>

#include "tinyio/check.hpp"

namespace tinyio {

namespace {

// -fstack-clash-protection only works if no two probes can straddle the guard.
// GCC on AArch64 probes every 64 KiB by default, so one 4 KiB page is too small.
#if defined(__aarch64__)
constexpr std::size_t min_guard = 64 * 1024;
#else
constexpr std::size_t min_guard = 4 * 1024;
#endif

// PIDFD_SELF_PROCESS on Linux 6.17+ (6.15/6.16 headers defined it as -20000).
constexpr int k_pidfd_self_process = -10001;
constexpr std::size_t k_guard_batch = 128;

#ifndef MADV_GUARD_INSTALL
#    define MADV_GUARD_INSTALL 102
#endif

}  // namespace

StackArena::StackArena(std::size_t count, std::size_t stack_size) : count_(count) {
    TINYIO_CHECK(count > 0) << "Max fibers cannot be 0";
    TINYIO_CHECK(stack_size > 0) << "Stack size cannot be 0";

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

    std::array<iovec, k_guard_batch> iovecs{};
    for (std::size_t i = 0; i < count_;) {
        const std::size_t batch = std::min(k_guard_batch, count_ - i);
        for (std::size_t j = 0; j < batch; ++j) {
            iovecs[j] = {.iov_base = base_ + (i + j) * slot_size_, .iov_len = guard};
        }
        std::size_t done = 0;
        while (done < batch) {
            const int64_t rc =
                ::syscall(SYS_process_madvise, k_pidfd_self_process, iovecs.data() + done,
                          batch - done, MADV_GUARD_INSTALL, 0U);
            if (rc < 0) {
                if (errno == EINTR) {
                    continue;
                }
                const int err = errno;
                munmap(base_, count_ * slot_size_);
                throw std::system_error(err, std::generic_category(), "process_madvise guard");
            }
            const std::size_t advised = static_cast<std::size_t>(rc) / guard;
            if (advised == 0) {
                munmap(base_, count_ * slot_size_);
                throw std::system_error(EIO, std::generic_category(), "process_madvise guard");
            }
            done += advised;
        }
        i += batch;
    }
}

StackArena::~StackArena() { munmap(base_, count_ * slot_size_); }

Stack StackArena::operator[](std::size_t i) const noexcept {
    assert(i < count_);
    std::byte* slot_end = base_ + (i + 1) * slot_size_;
    return {.bottom = slot_end - stack_size_, .size = stack_size_};
}

}  // namespace tinyio
