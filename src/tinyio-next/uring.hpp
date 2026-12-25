#pragma once

#include <sys/eventfd.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <system_error>
#include <thread>

#include <liburing.h>
#include <liburing/io_uring.h>

#include "tinyio/check.hpp"

#include "tinyio-next/fiber.hpp"

namespace tinyio::next {
struct IoWaiter {
    Fiber* fiber = nullptr;
    std::int32_t res = 0;
    std::uint32_t flags = 0;
};

enum class UringID : std::uint16_t {};

/// These are mandatory base flags
inline constexpr unsigned k_uring_flags = IORING_SETUP_CLAMP | IORING_SETUP_R_DISABLED |
                                          IORING_SETUP_NO_SQARRAY | IORING_SETUP_SUBMIT_ALL |
                                          IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN |
                                          IORING_SETUP_TASKRUN_FLAG | IORING_SETUP_CQSIZE;

struct RingConfig {
    std::uint32_t sq_entries = 1024;
    std::uint32_t cq_entries = 16384;
};

namespace detail {
struct Uring {
    io_uring raw{};
    // Give an id to the ring
    UringID id{0};
    std::thread::id owner_thread{};
    int wake_fd{-1};
    std::uint64_t wake_buf{0};
    bool wake_armed{false};
    bool activated{false};

    Uring(const Uring&) = delete;
    Uring& operator=(const Uring&) = delete;
    Uring(Uring&&) = delete;
    Uring& operator=(Uring&&) = delete;

    ~Uring() noexcept {
        io_uring_queue_exit(&raw);
        if (wake_fd >= 0) {
            ::close(wake_fd);
        }
    }

    // Create a Ring without enabling it. This allow the ring to be constructed on the main thread
    // while the event loop can run in a separated thread
    explicit Uring(const RingConfig& cfg, UringID ring_id) : id(ring_id) {
        io_uring_params params{};
        // disable the ring first (kUringBaseFlags already includes IORING_SETUP_R_DISABLED)
        params.flags |= k_uring_flags;
        params.cq_entries = cfg.cq_entries;

        wake_fd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        if (wake_fd < 0) {
            throw std::system_error(errno, std::generic_category(), "eventfd failed");
        }

        if (const int rc = io_uring_queue_init_params(cfg.sq_entries, &raw, &params); rc < 0) {
            ::close(wake_fd);
            wake_fd = -1;
            throw std::system_error(-rc, std::generic_category(),
                                    "io_uring_queue_init_params failed");
        }
    }

    // Thread-safe wakeup for cross-thread stop_token callbacks.
    void Wake() const noexcept {
        constexpr std::uint64_t one = 1;
        ssize_t n = 0;
        do {
            n = ::write(wake_fd, &one, sizeof(one));
        } while (n < 0 && errno == EINTR);
    }

    void Activate() {
        if (activated) {
            TINYIO_CHECK(owner_thread == std::this_thread::get_id())
                << "Cannot run ring from a different thread than the one that activated it";
            return;
        }

        if (const int rc = io_uring_enable_rings(&raw); rc < 0) {
            throw std::system_error(-rc, std::generic_category(), "failed to activate ring");
        }

        owner_thread = std::this_thread::get_id();
        activated = true;
    }
};
}  // namespace detail
}  // namespace tinyio::next
