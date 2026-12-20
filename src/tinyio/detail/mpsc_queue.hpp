#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <memory>
#include <new>
#include <type_traits>
#include <utility>

namespace tinyio::detail {

/// A bounded Multi-Producer Single-Consumer (MPSC) ring buffer (Vyukov design).
/// Producers claim a slot with a CAS on enqueue_pos_ and publish it with a release
/// store on the slot's sequence counter. Not strictly lock-free for the consumer:
/// a producer preempted between its CAS and its publish store holds up that slot
/// and everything after it until it resumes.
template <typename T>
class MpscQueue {
    static_assert(std::is_nothrow_move_constructible_v<T>);
    static_assert(std::is_nothrow_move_assignable_v<T>);
    static_assert(std::is_nothrow_destructible_v<T>);

    struct alignas(64) Slot {
        std::atomic<std::size_t> sequence{0};
        alignas(T) std::array<std::byte, sizeof(T)> storage{};
    };

public:
    explicit MpscQueue(const std::size_t capacity = 4096)
        : capacity_(std::bit_ceil(std::max<std::size_t>(capacity, 2U))),
          mask_(capacity_ - 1U),
          slots_(std::make_unique<Slot[]>(capacity_)) {  // NOLINT(modernize-avoid-c-arrays)
        for (std::size_t i = 0; i < capacity_; ++i) {
            slots_[i].sequence.store(i, std::memory_order_relaxed);
        }
    }

    ~MpscQueue() noexcept {
        if (!slots_) {
            return;
        }
        for (;;) {
            Slot& slot = slots_[dequeue_pos_ & mask_];
            const std::size_t seq = slot.sequence.load(std::memory_order_acquire);
            if (static_cast<std::ptrdiff_t>(seq - (dequeue_pos_ + 1U)) != 0) {
                break;
            }
            std::destroy_at(std::launder(reinterpret_cast<T*>(slot.storage.data())));
            ++dequeue_pos_;
        }
    }

    MpscQueue(const MpscQueue&) = delete;
    MpscQueue& operator=(const MpscQueue&) = delete;
    MpscQueue(MpscQueue&&) = delete;
    MpscQueue& operator=(MpscQueue&&) = delete;

    /// Enqueue an item. Can be called from any thread.
    /// Returns true on success, false if the queue is full.
    bool Enqueue(T&& data) noexcept {
        std::size_t pos = enqueue_pos_.load(std::memory_order_relaxed);
        for (;;) {
            Slot& slot = slots_[pos & mask_];
            const std::size_t seq = slot.sequence.load(std::memory_order_acquire);
            const auto diff = static_cast<std::ptrdiff_t>(seq - pos);

            if (diff < 0) {
                return false;
            }

            if (diff > 0) {
                pos = enqueue_pos_.load(std::memory_order_relaxed);
            }

            else {
                if (enqueue_pos_.compare_exchange_weak(pos, pos + 1U, std::memory_order_seq_cst,
                                                       std::memory_order_relaxed)) {
                    std::construct_at(reinterpret_cast<T*>(slot.storage.data()), std::move(data));
                    slot.sequence.store(pos + 1U, std::memory_order_release);
                    return true;
                }
            }
        }
    }

    /// True when no item is queued or mid-enqueue. Consumer-thread only.
    [[nodiscard]] bool Empty() const noexcept {
        return enqueue_pos_.load(std::memory_order_seq_cst) == dequeue_pos_;
    }

    /// Try to dequeue an item. Must ONLY be called from the single consumer thread.
    bool TryDequeue(T& out_data) noexcept {
        Slot& slot = slots_[dequeue_pos_ & mask_];
        const std::size_t seq = slot.sequence.load(std::memory_order_acquire);
        const auto diff = static_cast<std::ptrdiff_t>(seq - (dequeue_pos_ + 1U));
        if (diff != 0) {
            return false;
        }
        T* ptr = std::launder(reinterpret_cast<T*>(slot.storage.data()));
        out_data = std::move(*ptr);
        std::destroy_at(ptr);
        slot.sequence.store(dequeue_pos_ + capacity_, std::memory_order_release);
        ++dequeue_pos_;
        return true;
    }

    /// Dequeue up to max_count items. Must ONLY be called from the single consumer thread.
    std::size_t TryDequeueBulk(T* out_items, const std::size_t max_count) noexcept {
        std::size_t count = 0;
        while (count < max_count && TryDequeue(out_items[count])) {
            ++count;
        }
        return count;
    }

private:
    std::size_t capacity_;
    std::size_t mask_;
    std::unique_ptr<Slot[]> slots_;  // NOLINT(modernize-avoid-c-arrays)
    alignas(64) std::atomic<std::size_t> enqueue_pos_{0};
    alignas(64) std::size_t dequeue_pos_{0};
};

}  // namespace tinyio::detail
