#pragma once

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <numeric>
#include <vector>

#include "tinyio/check.hpp"

namespace tinyio::detail {

namespace fiber {
struct Fiber;
}

using OpToken = std::uint64_t;

enum class OpState : std::uint8_t { none, in_flight, canceled, done };

struct Op {
    fiber::Fiber* fiber = nullptr;  // 8B
    std::int32_t cqe_res = 0;       // 4B
    std::uint16_t generation = 0;   // 2B (ABA counter)
    OpState state = OpState::none;  // 1B (+ 1B padding = 16B)
};
static_assert(sizeof(Op) == 16);

class OpRegistry {
public:
    OpRegistry() noexcept = default;
    explicit OpRegistry(const std::size_t capacity) { Init(capacity); }

    void Init(const std::size_t capacity) {
        TINYIO_CHECK(ops_.empty()) << "OpRegistry::Init called twice";
        TINYIO_CHECK(capacity > 0 && capacity <= std::numeric_limits<std::uint32_t>::max())
            << "OpRegistry capacity must be in [1, UINT32_MAX]";
        ops_.resize(capacity);
        free_ids_.resize(capacity);
        // Seed descending so slot 0 pops first and LIFO keeps hot slots in L1.
        std::ranges::iota(free_ids_.rbegin(), free_ids_.rend(), std::uint32_t{0});
    }

    OpRegistry(const OpRegistry&) = delete;
    OpRegistry& operator=(const OpRegistry&) = delete;
    OpRegistry(OpRegistry&&) = delete;
    OpRegistry& operator=(OpRegistry&&) = delete;

    [[nodiscard]] static constexpr OpToken EncodeToken(const std::uint16_t gen,
                                                       const std::uint32_t slot_id) noexcept {
        return (static_cast<OpToken>(gen) << 32U) | static_cast<OpToken>(slot_id);
    }

    [[nodiscard]] static constexpr std::uint32_t DecodeSlot(const OpToken token) noexcept {
        return static_cast<std::uint32_t>(token & 0xFFFF'FFFFULL);
    }

    [[nodiscard]] static constexpr std::uint16_t DecodeGen(const OpToken token) noexcept {
        return static_cast<std::uint16_t>((token >> 32U) & 0xFFFFULL);
    }

    [[nodiscard]] bool HasFreeSlot() const noexcept { return !free_ids_.empty(); }
    [[nodiscard]] std::size_t Available() const noexcept { return free_ids_.size(); }

    [[nodiscard]] OpToken Acquire(fiber::Fiber* owner) noexcept {
        assert(owner != nullptr);
        assert(!free_ids_.empty());

        const std::uint32_t slot_id = free_ids_.back();
        free_ids_.pop_back();

        Op& op = ops_[slot_id];
        assert(op.state == OpState::none);

        op.fiber = owner;
        op.cqe_res = 0;
        op.state = OpState::in_flight;
        return EncodeToken(op.generation, slot_id);
    }

    [[nodiscard]] bool IsInFlight(const OpToken token) const noexcept {
        if ((token >> 48U) != 0) {
            return false;
        }
        const std::uint32_t slot_id = DecodeSlot(token);
        if (slot_id >= ops_.size()) {
            return false;
        }
        const Op& op = ops_[slot_id];
        return op.generation == DecodeGen(token) && op.state == OpState::in_flight;
    }

    [[nodiscard]] bool TryMarkCanceled(const OpToken token) noexcept {
        if (!IsInFlight(token)) {
            return false;
        }
        ops_[DecodeSlot(token)].state = OpState::canceled;
        return true;
    }

    [[nodiscard]] fiber::Fiber* Complete(const OpToken token, const std::int32_t cqe_res) noexcept {
        Op& op = ResolveChecked(token);
        assert(op.state == OpState::in_flight || op.state == OpState::canceled);

        op.cqe_res = cqe_res;
        op.state = OpState::done;
        return op.fiber;
    }

    [[nodiscard]] std::int32_t Release(const OpToken token) noexcept {
        Op& op = ResolveChecked(token);
        assert(op.state == OpState::done);

        const std::int32_t res = op.cqe_res;
        op.fiber = nullptr;
        op.cqe_res = 0;
        op.state = OpState::none;
        op.generation = static_cast<std::uint16_t>(op.generation + 1U);
        free_ids_.push_back(DecodeSlot(token));
        return res;
    }

private:
    [[nodiscard]] Op& ResolveChecked(const OpToken token) noexcept {
        assert((token >> 48U) == 0);
        const std::uint32_t slot_id = DecodeSlot(token);
        assert(slot_id < ops_.size());

        Op& op = ops_[slot_id];
        assert(op.generation == DecodeGen(token));
        return op;
    }

    std::vector<Op> ops_;
    std::vector<std::uint32_t> free_ids_;
};

}  // namespace tinyio::detail
