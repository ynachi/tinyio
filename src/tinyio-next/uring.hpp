#pragma once

#include <print>
#include <system_error>
#include <liburing.h>

namespace tinyio::next {
    enum class UringID : std::uint16_t {};

    /// These are mandatory base flags
    inline constexpr unsigned k_uring_base_flags = IORING_SETUP_CLAMP | IORING_SETUP_R_DISABLED |
                                                   IORING_SETUP_NO_SQARRAY | IORING_SETUP_SUBMIT_ALL;

    /// Default io uring flag
    inline constexpr unsigned k_uring_default_additional_flag =
        IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN | IORING_SETUP_TASKRUN_FLAG;

    struct RingConfig {
        /// Additional flags passed to io_uring
        unsigned additional_uring_flags = k_uring_default_additional_flag;

        /// Number of submission queue entries requested from io_uring. The kernel
        /// sizes the completion queue to 2x the submission queue automatically.
        std::uint32_t sq_entries = 16384;

        std::uint32_t sq_thread_idle_ms = 2000;
        // -1 means don't pin to a specific CPU
        int sq_thread_cpu = -1;

    };

    namespace detail {
    struct Uring {
        io_uring raw{};
        // Give an id to the ring
        UringID id{0};
        bool activated{false};

        Uring(const Uring&) = delete;
        Uring& operator=(const Uring&) = delete;
        Uring(Uring&&) = delete;
        Uring& operator=(Uring&&) = delete;

        ~Uring() noexcept {
            io_uring_queue_exit(&raw);
        }

        // Create a Ring without enabling it. This allow the ring to be constructed on the main thread
        // while the event loop can run in a separated thread
        explicit Uring(const RingConfig& cfg) {
            io_uring_params params{};

            // disable the ring first (kUringBaseFlags already includes IORING_SETUP_R_DISABLED)
            params.flags |= k_uring_base_flags | cfg.additional_uring_flags;

            // Safely configure SQPOLL if requested
            if (params.flags & IORING_SETUP_SQPOLL) {
                params.sq_thread_idle = cfg.sq_thread_idle_ms;
                if (cfg.sq_thread_cpu >= 0) {
                    params.flags |= IORING_SETUP_SQ_AFF;
                    params.sq_thread_cpu = static_cast<std::uint32_t>(cfg.sq_thread_cpu);
                }
            }

            // Throw on incompatible things, we allow exceptions on initializations
            if ((params.flags & IORING_SETUP_SQPOLL) && (params.flags & IORING_SETUP_DEFER_TASKRUN)) {
	            throw std::system_error(EINVAL, std::generic_category(),
                                        "IORING_SETUP_DEFER_TASKRUN and IORING_SETUP_SQPOLL are not compatible");
            }

            if (const int rc = io_uring_queue_init_params(cfg.sq_entries, &raw, &params); rc < 0) {
                throw std::system_error(-rc, std::generic_category(), "io_uring_queue_init_params faild");
            }

            // setup the wakep eventfd here (for std::stop_token to properly work)

        }

        void Activate() {
            if (activated) {
                std::println("[Warning] the ring is already activated");
                return;
            }

            if (const int rc =
                    io_uring_register(static_cast<unsigned int>(raw.ring_fd),
                                      static_cast<unsigned int>(IORING_REGISTER_ENABLE_RINGS), nullptr, 0);
                rc < 0) {
                throw std::system_error(-rc, std::generic_category(), "failed to activate ring");
            }

            activated = true;
        }
    };
    }  // namespace detail
}  // namespace tinyio::next
