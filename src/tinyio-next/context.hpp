#pragma once
// Step 1. Stack switching. Knows nothing about fibers or io_uring.
//
// Three things believe there is one stack per thread, and must be told
// otherwise on every switch:
//   - C++ exceptions: the list of exceptions being handled is per thread.
//   - AddressSanitizer (ASan): tracks the bounds of the current stack.
//   - ThreadSanitizer (TSan): tracks the call stack and history of each thread.
// The sanitizer parts compile to nothing in normal builds.

#include <cxxabi.h>

#include <cstring>

#include "tinyio-next/stack.hpp"

#if defined(__has_feature)  // Clang, and GCC 14+
#    if __has_feature(address_sanitizer)
#        ifndef TINYIO_ASAN_ENABLED
#            define TINYIO_ASAN_ENABLED 1
#        endif
#    endif
#    if __has_feature(thread_sanitizer)
#        ifndef TINYIO_TSAN_ENABLED
#            define TINYIO_TSAN_ENABLED 1
#        endif
#    endif
#endif
#if defined(__SANITIZE_ADDRESS__) && !defined(TINYIO_ASAN_ENABLED)  // GCC
#    define TINYIO_ASAN_ENABLED 1
#endif
#if defined(__SANITIZE_THREAD__) && !defined(TINYIO_TSAN_ENABLED)
#    define TINYIO_TSAN_ENABLED 1
#endif
#ifndef TINYIO_ASAN_ENABLED
#    define TINYIO_ASAN_ENABLED 0
#endif
#ifndef TINYIO_TSAN_ENABLED
#    define TINYIO_TSAN_ENABLED 0
#endif

#if TINYIO_ASAN_ENABLED
#    include <sanitizer/common_interface_defs.h>
#endif
#if TINYIO_TSAN_ENABLED
#    include <sanitizer/tsan_interface.h>
#endif

namespace tinyio::next {

// What __cxa_get_globals() points to. The type is opaque in <cxxabi.h>, but the
// Itanium C++ ABI fixes its layout, for libstdc++ and libc++ alike.
struct ExceptionState {
    void* caught = nullptr;     // exceptions inside a catch block
    unsigned int uncaught = 0;  // exceptions still looking for one
};

// Something that can be switched to: a fiber, or the scheduler.
struct Context {
    void* sp = nullptr;         // where to continue; valid while not running
    ExceptionState exceptions;  // likewise

#if TINYIO_ASAN_ENABLED || TINYIO_TSAN_ENABLED
    Context* resumed_by = nullptr;
    bool ending = false;
#endif
#if TINYIO_ASAN_ENABLED
    const void* bottom = nullptr;  // bounds of the stack it runs on
    std::size_t size = 0;
    void* fake_stack = nullptr;  // where ASan may keep locals instead
#endif
#if TINYIO_TSAN_ENABLED
    void* tsan_fiber = nullptr;
#endif
};

// Makes an empty stack look like a suspended context: the first switch to the
// result calls entry(arg). `entry` must call context_started first, and
// context_ending before its last switch. It must never return: there is no
// caller below it.
Context ForgeStack(Stack stack, void (*entry)(void*), void* arg);

// context.S. Call switch_context instead.
extern "C" void SwitchStack(void** save_sp, void* load_sp) noexcept;

// `self` has just gained control.
inline void ContextStarted([[maybe_unused]] Context& self) noexcept {
#if TINYIO_ASAN_ENABLED
    // Also tells us the bounds of the stack we came from. That is how we learn
    // those of the scheduler, whose stack we did not allocate.
    __sanitizer_finish_switch_fiber(self.fake_stack, &self.resumed_by->bottom,
                                    &self.resumed_by->size);
#endif
#if TINYIO_TSAN_ENABLED
    // A context cannot destroy its own TSan state, so its successor does.
    if (self.resumed_by->ending) {
        __tsan_destroy_fiber(self.resumed_by->tsan_fiber);
    }
#endif
}

// The next switch away from `self` is its last.
inline void ContextEnding([[maybe_unused]] Context& self) noexcept {
#if TINYIO_ASAN_ENABLED || TINYIO_TSAN_ENABLED
    self.ending = true;
#endif
}

// Saves the current context in `from` and continues `to`. Returns when
// something switches back to `from`. Both must stay on the same thread.
inline void SwitchContext(Context& from, Context& to) noexcept {
    void* exceptions = abi::__cxa_get_globals();
    std::memcpy(&from.exceptions, exceptions, sizeof(ExceptionState));
    std::memcpy(exceptions, &to.exceptions, sizeof(ExceptionState));

    void* const to_sp = to.sp;
#if TINYIO_ASAN_ENABLED || TINYIO_TSAN_ENABLED
    to.resumed_by = &from;
#endif
#if TINYIO_ASAN_ENABLED
    __sanitizer_start_switch_fiber(from.ending ? nullptr : &from.fake_stack, to.bottom, to.size);
#endif
#if TINYIO_TSAN_ENABLED
    from.tsan_fiber = __tsan_get_current_fiber();
    __tsan_switch_to_fiber(to.tsan_fiber, 0);  // nothing may run before the switch
#endif
    SwitchStack(&from.sp, to_sp);
    ContextStarted(from);
}

}  // namespace tinyio::next
