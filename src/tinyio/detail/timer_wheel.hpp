#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>

#include "tinyio/detail/fiber.hpp"

namespace tinyio::detail {

/// Monotonic clock in nanoseconds, matching std::chrono::steady_clock.
[[nodiscard]] inline uint64_t MonotonicNowNs() noexcept {
    const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count();
    return ns > 0 ? static_cast<uint64_t>(ns) : 0;
}

/// Unsigned nanosecond addition that saturates at UINT64_MAX instead of wrapping.
[[nodiscard]] constexpr uint64_t SaturatingAddNs(const uint64_t a, const uint64_t b) noexcept {
    return a > std::numeric_limits<uint64_t>::max() - b ? std::numeric_limits<uint64_t>::max()
                                                        : a + b;
}

/// \brief 4-level × 64-slot intrusive cascading timing wheel (1 ms base tick).
///
/// Design goals:
///   - Zero heap allocations: intrusive doubly-linked lists via Fiber::timer_prev
///     and Fiber::timer_next (stored outside Fiber's hot first cache line).
///   - O(1) Arm() and O(1) Disarm() across a ~4.66-hour horizon (4 levels × 64 slots),
///     with an overflow list for deadlines beyond that horizon.
///   - 1 ms granularity (k_tick_ns) with per-level 64-bit occupancy bitmaps so
///     NsUntilNext() jumps directly to the next occupied slot or cascade boundary.
///   - Single-threaded: owner-thread only, like the rest of the runtime.
class TimerWheel {
public:
    static constexpr uint64_t k_tick_ns = 1'000'000ULL;              ///< 1 ms base tick
    static constexpr size_t k_levels = 4;                            ///< L0..L3
    static constexpr size_t k_level_bits = 6;                        ///< 64 slots per level
    static constexpr size_t k_slots_per_level = 1U << k_level_bits;  ///< 64
    static constexpr uint64_t k_slot_mask = k_slots_per_level - 1;   ///< 63
    /// 64^4 ticks = 16,777,216 ms (~4.66 hours).
    static constexpr uint64_t k_max_wheel_ticks = uint64_t{1} << (k_levels * k_level_bits);
    static constexpr uint8_t k_overflow_level = static_cast<uint8_t>(k_levels);

    /// Arm a deadline for @p f using @p now_ns as the reference current time.
    /// Pre: f is not currently armed.
    void Arm(fiber::Fiber* f, const uint64_t deadline_ns, const uint64_t now_ns) noexcept {
        assert(f != nullptr && !f->timer_armed);
        const uint64_t now_tick = now_ns / k_tick_ns;
        if (armed_ == 0) {
            last_tick_ = now_tick;
        }
        f->operation.deadline_ns = deadline_ns;
        f->timer_armed = true;
        ++armed_;
        Insert(f);
    }

    /// Disarm @p f if armed. O(1), idempotent.
    void Disarm(fiber::Fiber* f) noexcept {
        if (!f->timer_armed) {
            return;
        }
        Unlink(f);
        f->timer_armed = false;
        f->operation.deadline_ns = 0;
        --armed_;
    }

    [[nodiscard]] bool HasArmed() const noexcept { return armed_ != 0; }

    /// Pop every fiber whose deadline <= @p now_ns and invoke @p on_expired on each.
    /// Cascades higher levels and eligible overflow entries forward before invoking
    /// callbacks, so @p on_expired may safely call Arm() or Disarm().
    template <class Fn>
    void Expire(const uint64_t now_ns, Fn&& on_expired) noexcept {
        const uint64_t cur = now_ns / k_tick_ns;
        if (armed_ == 0) {
            last_tick_ = cur;
            return;
        }
        if (cur < last_tick_) {
            return;
        }

        fiber::Fiber* candidates = nullptr;

        auto pop_slots = [&](const size_t level, const uint64_t start_slot,
                             const uint64_t count) noexcept {
            uint64_t mask = occupied_[level];
            if (mask == 0 || count == 0) {
                return;
            }
            if (count < k_slots_per_level) {
                const uint64_t range = (uint64_t{1} << count) - 1;
                mask &= std::rotl(range, static_cast<int>(start_slot));
            }
            while (mask != 0) {
                const size_t s = static_cast<size_t>(std::countr_zero(mask));
                mask &= mask - 1;
                occupied_[level] &= ~(uint64_t{1} << s);
                fiber::Fiber* node = slots_[level][s];
                slots_[level][s] = nullptr;
                while (node != nullptr) {
                    fiber::Fiber* next = node->timer_next;
                    node->timer_prev = nullptr;
                    node->timer_next = candidates;
                    candidates = node;
                    node = next;
                }
            }
        };

        const uint64_t tick_diff = cur - last_tick_;
        const uint64_t l0_count =
            tick_diff >= k_slots_per_level ? k_slots_per_level : tick_diff + 1;
        pop_slots(0, last_tick_ & k_slot_mask, l0_count);

        for (size_t level = 1; level < k_levels; ++level) {
            const size_t shift = level * k_level_bits;
            const uint64_t prev_b = last_tick_ >> shift;
            const uint64_t cur_b = cur >> shift;
            if (cur_b > prev_b) {
                pop_slots(level, (prev_b + 1) & k_slot_mask, cur_b - prev_b);
            }
        }

        const uint64_t horizon_end_tick =
            (cur <= std::numeric_limits<uint64_t>::max() - k_max_wheel_ticks)
                ? (cur + k_max_wheel_ticks)
                : std::numeric_limits<uint64_t>::max();
        if (overflow_head_ != nullptr && (overflow_min_ns_ / k_tick_ns) < horizon_end_tick) {
            fiber::Fiber* node = overflow_head_;
            overflow_head_ = nullptr;
            overflow_min_ns_ = std::numeric_limits<uint64_t>::max();
            while (node != nullptr) {
                fiber::Fiber* next = node->timer_next;
                node->timer_prev = nullptr;
                node->timer_next = candidates;
                candidates = node;
                node = next;
            }
        }

        last_tick_ = cur;

        fiber::Fiber* expired_head = nullptr;
        fiber::Fiber* expired_tail = nullptr;
        while (candidates != nullptr) {
            fiber::Fiber* f = candidates;
            candidates = candidates->timer_next;
            f->timer_prev = nullptr;
            f->timer_next = nullptr;

            if (f->operation.deadline_ns <= now_ns) {
                f->timer_armed = false;
                f->operation.deadline_ns = 0;
                --armed_;
                if (expired_tail != nullptr) {
                    expired_tail->timer_next = f;
                } else {
                    expired_head = f;
                }
                expired_tail = f;
            } else {
                Insert(f);
            }
        }

        fiber::Fiber* f = expired_head;
        while (f != nullptr) {
            fiber::Fiber* next = f->timer_next;
            f->timer_next = nullptr;
            on_expired(f);
            f = next;
        }
    }

    /// Nanoseconds until the next timer expiration or cascade point, or nullopt
    /// when nothing is armed.
    [[nodiscard]] std::optional<uint64_t> NsUntilNext(const uint64_t now_ns) const noexcept {
        if (armed_ == 0) {
            return std::nullopt;
        }

        auto tick_to_ns = [](const uint64_t tick) noexcept -> uint64_t {
            constexpr uint64_t k_max_tick = std::numeric_limits<uint64_t>::max() / k_tick_ns;
            return tick >= k_max_tick ? std::numeric_limits<uint64_t>::max() : tick * k_tick_ns;
        };

        uint64_t earliest_ns = std::numeric_limits<uint64_t>::max();

        if (occupied_[0] != 0) {
            const uint64_t base_slot = last_tick_ & k_slot_mask;
            const uint64_t off = CountrZero(std::rotr(occupied_[0], static_cast<int>(base_slot)));
            const uint64_t wake_tick = last_tick_ <= std::numeric_limits<uint64_t>::max() - off - 1
                                           ? last_tick_ + off + 1
                                           : std::numeric_limits<uint64_t>::max();
            earliest_ns = std::min(earliest_ns, tick_to_ns(wake_tick));
        }

        for (size_t level = 1; level < k_levels; ++level) {
            if (occupied_[level] == 0) {
                continue;
            }
            const size_t shift = level * k_level_bits;
            const uint64_t next_bucket = (last_tick_ >> shift) + 1;
            const uint64_t start_slot = next_bucket & k_slot_mask;
            const uint64_t off =
                CountrZero(std::rotr(occupied_[level], static_cast<int>(start_slot)));
            const uint64_t bucket_idx = next_bucket + off;
            const uint64_t cascade_tick =
                (bucket_idx <= (std::numeric_limits<uint64_t>::max() >> shift))
                    ? (bucket_idx << shift)
                    : std::numeric_limits<uint64_t>::max();
            earliest_ns = std::min(earliest_ns, tick_to_ns(cascade_tick));
        }

        if (overflow_head_ != nullptr) {
            constexpr uint64_t k_horizon_ns = (k_max_wheel_ticks - 1) * k_tick_ns;
            const uint64_t enter_ns =
                overflow_min_ns_ > k_horizon_ns ? overflow_min_ns_ - k_horizon_ns : 0;
            earliest_ns = std::min(earliest_ns, enter_ns);
        }

        return earliest_ns > now_ns ? earliest_ns - now_ns : 0;
    }

private:
    [[nodiscard]] static constexpr uint64_t CountrZero(const uint64_t word) noexcept {
        return static_cast<uint64_t>(static_cast<unsigned int>(std::countr_zero(word)));
    }

    void Insert(fiber::Fiber* f) noexcept {
        const uint64_t exp_tick = f->operation.deadline_ns / k_tick_ns;
        if (exp_tick <= last_tick_) {
            PushToSlot(0, static_cast<uint8_t>(last_tick_ & k_slot_mask), f);
            return;
        }

        const uint64_t delta = exp_tick - last_tick_;
        if (delta < (uint64_t{1} << k_level_bits)) {
            PushToSlot(0, static_cast<uint8_t>(exp_tick & k_slot_mask), f);
        } else if (delta < (uint64_t{1} << (2 * k_level_bits))) {
            PushToSlot(1, static_cast<uint8_t>((exp_tick >> k_level_bits) & k_slot_mask), f);
        } else if (delta < (uint64_t{1} << (3 * k_level_bits))) {
            PushToSlot(2, static_cast<uint8_t>((exp_tick >> (2 * k_level_bits)) & k_slot_mask), f);
        } else if (delta < k_max_wheel_ticks) {
            PushToSlot(3, static_cast<uint8_t>((exp_tick >> (3 * k_level_bits)) & k_slot_mask), f);
        } else {
            f->timer_prev = nullptr;
            f->timer_next = overflow_head_;
            if (overflow_head_ != nullptr) {
                overflow_head_->timer_prev = f;
            }
            overflow_head_ = f;
            f->timer_level = k_overflow_level;
            f->timer_slot = 0;
            overflow_min_ns_ = std::min(overflow_min_ns_, f->operation.deadline_ns);
        }
    }

    void PushToSlot(const uint8_t level, const uint8_t slot, fiber::Fiber* f) noexcept {
        fiber::Fiber*& head = slots_[level][slot];
        f->timer_prev = nullptr;
        f->timer_next = head;
        if (head != nullptr) {
            head->timer_prev = f;
        }
        head = f;
        f->timer_level = level;
        f->timer_slot = slot;
        occupied_[level] |= (uint64_t{1} << slot);
    }

    void Unlink(fiber::Fiber* f) noexcept {
        if (f->timer_level == k_overflow_level) {
            if (f->timer_prev != nullptr) {
                f->timer_prev->timer_next = f->timer_next;
            } else {
                overflow_head_ = f->timer_next;
            }
            if (f->timer_next != nullptr) {
                f->timer_next->timer_prev = f->timer_prev;
            }
            if (overflow_head_ == nullptr) {
                overflow_min_ns_ = std::numeric_limits<uint64_t>::max();
            }
        } else {
            fiber::Fiber*& head = slots_[f->timer_level][f->timer_slot];
            if (f->timer_prev != nullptr) {
                f->timer_prev->timer_next = f->timer_next;
            } else {
                head = f->timer_next;
            }
            if (f->timer_next != nullptr) {
                f->timer_next->timer_prev = f->timer_prev;
            }
            if (head == nullptr) {
                occupied_[f->timer_level] &= ~(uint64_t{1} << f->timer_slot);
            }
        }
        f->timer_prev = nullptr;
        f->timer_next = nullptr;
    }

    std::array<uint64_t, k_levels> occupied_{};
    std::array<std::array<fiber::Fiber*, k_slots_per_level>, k_levels> slots_{};
    fiber::Fiber* overflow_head_ = nullptr;
    uint64_t overflow_min_ns_ = std::numeric_limits<uint64_t>::max();
    uint64_t last_tick_ = 0;
    size_t armed_ = 0;
};

}  // namespace tinyio::detail
