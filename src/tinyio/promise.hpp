#pragma once
// Single-shot, single-waiter cross-thread promise bound to one Runtime.
// Set() is thread-safe and infallible (reuses the embedded ReplyNode — zero heap
// allocation). Wait() MUST be called once from a running fiber on `rt`.

#include <atomic>
#include <cassert>
#include <concepts>
#include <cstdint>
#include <optional>
#include <type_traits>
#include <utility>

#include "tinyio/check.hpp"
#include "tinyio/fiber.hpp"
#include "tinyio/runtime.hpp"

namespace tinyio {

namespace detail {

class PromiseBase {
public:
    PromiseBase(const PromiseBase&) = delete;
    PromiseBase& operator=(const PromiseBase&) = delete;
    PromiseBase(PromiseBase&&) = delete;
    PromiseBase& operator=(PromiseBase&&) = delete;

protected:
    static constexpr std::uint8_t k_empty = 0;
    static constexpr std::uint8_t k_waiting = 1;
    static constexpr std::uint8_t k_ready = 2;
    static constexpr std::uint8_t k_consumed = 3;

    struct ReplyNode : Runtime::RemoteTask {
        PromiseBase* promise = nullptr;
    };

    explicit PromiseBase(Runtime& rt) noexcept : rt_(rt) {
        reply_.promise = this;
        reply_.run = &PromiseBase::OnReply;
    }

    ~PromiseBase() {
        TINYIO_CHECK(state_.load(std::memory_order_acquire) != k_waiting)
            << "Promise destroyed while a fiber is waiting on it";
    }

    void AssertCanSet() const noexcept {
        const std::uint8_t s = state_.load(std::memory_order_relaxed);
        assert((s == k_empty || s == k_waiting) && "Promise::Set MUST be called at most once");
        (void)s;
    }

    void CompleteSet() noexcept {
        // Cache fields before publishing k_ready: if prev == k_empty, Wait() may
        // consume the value and destroy *this immediately on the fast path.
        Runtime& rt = rt_;
        ReplyNode* const reply = &reply_;
        const std::uint8_t prev = state_.exchange(k_ready, std::memory_order_acq_rel);
        TINYIO_CHECK(prev == k_empty || prev == k_waiting)
            << "Promise::Set MUST be called at most once";
        if (prev == k_waiting) {
            rt.EnqueueRemote(reply);
        }
    }

    void WaitFiber() noexcept {
        assert(rt_.IsOnOwnerThread() && "Promise::Wait MUST be called on its Runtime's thread");
        TINYIO_CHECK(rt_.current_ != nullptr)
            << "Promise::Wait MUST be called only from a running fiber";

        std::uint8_t expected = state_.load(std::memory_order_acquire);
        if (expected == k_ready) {
            state_.store(k_consumed, std::memory_order_relaxed);
            return;
        }
        TINYIO_CHECK(expected == k_empty) << "Promise::Wait MUST be called at most once";

        waiter_ = rt_.current_;
        ++rt_.in_flight_remote_;
        if (!state_.compare_exchange_strong(expected, k_waiting, std::memory_order_acq_rel,
                                            std::memory_order_acquire)) {
            assert(expected == k_ready);
            --rt_.in_flight_remote_;
            waiter_ = nullptr;
            state_.store(k_consumed, std::memory_order_relaxed);
            return;
        }
        rt_.Suspend();
        state_.store(k_consumed, std::memory_order_relaxed);
    }

    [[nodiscard]] bool Ready() const noexcept {
        return state_.load(std::memory_order_acquire) == k_ready;
    }

    Runtime& rt_;
    ReplyNode reply_{};
    Fiber* waiter_ = nullptr;
    std::atomic<std::uint8_t> state_{k_empty};

private:
    static void OnReply(Runtime& rt, Runtime::RemoteTask* self) noexcept {
        auto* p = static_cast<ReplyNode*>(self)->promise;
        assert(rt.in_flight_remote_ > 0);
        --rt.in_flight_remote_;
        Fiber* const f = std::exchange(p->waiter_, nullptr);
        assert(f != nullptr);
        rt.ready_.PushBack(f);
    }
};

}  // namespace detail

template <class T = void>
class Promise : private detail::PromiseBase {
    static_assert(!std::is_reference_v<T>, "Promise<T> cannot hold a reference");
    static_assert(!std::is_const_v<T> && !std::is_volatile_v<T>,
                  "Promise<T> value type must be unqualified");

public:
    explicit Promise(Runtime& rt) noexcept : PromiseBase(rt) {}
    ~Promise() = default;

    Promise(const Promise&) = delete;
    Promise& operator=(const Promise&) = delete;
    Promise(Promise&&) = delete;
    Promise& operator=(Promise&&) = delete;

    template <class U = T>
        requires(!std::same_as<std::remove_cvref_t<U>, Promise> && std::constructible_from<T, U>)
    void Set(U&& value) noexcept(std::is_nothrow_constructible_v<T, U>) {
        AssertCanSet();
        value_.emplace(std::forward<U>(value));
        CompleteSet();
    }

    [[nodiscard]] T Wait() noexcept(std::is_nothrow_move_constructible_v<T>) {
        WaitFiber();
        return std::move(*value_);
    }

    [[nodiscard]] bool IsReady() const noexcept { return Ready(); }

private:
    std::optional<T> value_;
};

template <>
class Promise<void> : private detail::PromiseBase {
public:
    explicit Promise(Runtime& rt) noexcept : PromiseBase(rt) {}
    ~Promise() = default;

    Promise(const Promise&) = delete;
    Promise& operator=(const Promise&) = delete;
    Promise(Promise&&) = delete;
    Promise& operator=(Promise&&) = delete;

    void Set() noexcept { CompleteSet(); }

    void Wait() noexcept { WaitFiber(); }

    [[nodiscard]] bool IsReady() const noexcept { return Ready(); }
};

}  // namespace tinyio
