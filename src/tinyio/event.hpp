#pragma once

// Tinyio events
// Multiple fibers wait at an event, waiting MUST happen inside a fiber
// When the event is posted, their all wakeup. Note: they are not immediatly resumed
// They move to the ready queue in FIFO order

#include <cassert>
#include <thread>

#include "tinyio/check.hpp"
#include "tinyio/fiber.hpp"
#include "tinyio/fiber_list.hpp"
#include "tinyio/runtime.hpp"

namespace tinyio {
class Event {
    tinyio::Runtime& rt_;
    tinyio::FiberList waiters_;
    bool set_{false};

public:
    explicit Event(tinyio::Runtime& rt) : rt_(rt) {}

    ~Event() { TINYIO_CHECK(waiters_.Empty()) << "Event destroyed while fibers are waiting on it"; }

    void Wait() noexcept {
        TINYIO_CHECK(rt_.current_) << "Event::Wait MUST be called only from a running fiber. Did "
                                      "you forget to wrap it in Spawn ?";
        if (set_) {
            return;
        }
        waiters_.PushBack(rt_.current_);
        rt_.Suspend();
    }

    void Set() noexcept {
        assert((!rt_.ring_.activated || rt_.ring_.owner_thread == std::this_thread::get_id()) &&
               "Event::Set MUST be called on the Runtime's thread");

        set_ = true;
        while (Fiber* f = waiters_.PopFront()) {
            rt_.ready_.PushBack(f);
        }
    }

    [[nodiscard]] bool IsSet() const noexcept { return set_; }
};
}  // namespace tinyio
