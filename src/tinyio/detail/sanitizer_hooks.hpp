#pragma once

#include <cstddef>

#include "tinyio/detail/stack.hpp"

#if defined(__has_feature)
#    if __has_feature(address_sanitizer)
#        define TINYIO_ASAN_ENABLED 1
#    endif
#    if __has_feature(thread_sanitizer)
#        define TINYIO_TSAN_ENABLED 1
#    endif
#endif

#if defined(__SANITIZE_ADDRESS__)
#    define TINYIO_ASAN_ENABLED 1
#endif

#if defined(__SANITIZE_THREAD__)
#    define TINYIO_TSAN_ENABLED 1
#endif

#ifndef TINYIO_ASAN_ENABLED
#    define TINYIO_ASAN_ENABLED 0
#endif
#ifndef TINYIO_TSAN_ENABLED
#    define TINYIO_TSAN_ENABLED 0
#endif

// Prevents ASAN from creating fake-stack frames for a function.
// Required on every function that calls TinyioSwitchContext, because
// ASAN's fake-stack mechanism conflicts with hand-rolled stack switches.
#if defined(__clang__) || defined(__GNUC__)
#    define TIO_NO_SANITIZE_ADDRESS __attribute__((no_sanitize("address")))
#    define TIO_NOINLINE __attribute__((noinline))
#else
#    define TIO_NO_SANITIZE_ADDRESS
#    define TIO_NOINLINE
#endif

#if TINYIO_ASAN_ENABLED
// The public fiber-switch interface of the sanitizer runtimes. Both GCC's
// libasan and Clang's compiler-rt export these two symbols; declaring them
// weak keeps the link working on runtimes that do not implement them, in
// which case the fiber switch simply stays uninstrumented.
#    if defined(__clang__) || defined(__GNUC__)
extern "C" void __sanitizer_start_switch_fiber(void** fake_stack_save, const void* bottom,
                                               std::size_t size) __attribute__((weak));
extern "C" void __sanitizer_finish_switch_fiber(void* fake_stack_save, const void** bottom_old,
                                                std::size_t* size_old) __attribute__((weak));
#    else
extern "C" void __sanitizer_start_switch_fiber(void** fake_stack_save, const void* bottom,
                                               std::size_t size);
extern "C" void __sanitizer_finish_switch_fiber(void* fake_stack_save, const void** bottom_old,
                                                std::size_t* size_old);
#    endif
#endif

#if TINYIO_TSAN_ENABLED
extern "C" void* __tsan_get_current_fiber(void);
extern "C" void* __tsan_create_fiber(unsigned flags);
extern "C" void __tsan_destroy_fiber(void* fiber);
extern "C" void __tsan_switch_to_fiber(void* fiber, unsigned flags);
#endif

namespace tinyio::detail {

struct ToolFiberState {
#if TINYIO_ASAN_ENABLED
    void* asan_fake_stack = nullptr;
    const void* asan_stack_bottom = nullptr;
    std::size_t asan_stack_size = 0;
#endif
#if TINYIO_TSAN_ENABLED
    void* tsan_fiber = nullptr;
    bool owns_tsan_fiber = false;
#endif
};

inline void ToolsCaptureCurrentThread(ToolFiberState& state) noexcept {
#if TINYIO_ASAN_ENABLED
    state.asan_fake_stack = nullptr;
    state.asan_stack_bottom = nullptr;
    state.asan_stack_size = 0;
#endif
#if TINYIO_TSAN_ENABLED
    state.tsan_fiber = __tsan_get_current_fiber();
    state.owns_tsan_fiber = false;
#endif
#if !TINYIO_ASAN_ENABLED && !TINYIO_TSAN_ENABLED
    (void)state;
#endif
}

inline void ToolsCreateFiber(ToolFiberState& state, const stack::Stack& stack) noexcept {
#if TINYIO_ASAN_ENABLED
    state.asan_fake_stack = nullptr;
    state.asan_stack_bottom = stack.low;
    state.asan_stack_size = stack.usable_size;
#else
    (void)stack;
#endif
#if TINYIO_TSAN_ENABLED
    state.tsan_fiber = __tsan_create_fiber(0);
    state.owns_tsan_fiber = true;
#endif
#if !TINYIO_ASAN_ENABLED && !TINYIO_TSAN_ENABLED
    (void)state;
#endif
}

inline void ToolsDestroyFiber(ToolFiberState& state) noexcept {
#if TINYIO_TSAN_ENABLED
    if (state.tsan_fiber != nullptr && state.owns_tsan_fiber) {
        __tsan_destroy_fiber(state.tsan_fiber);
    }
    state.tsan_fiber = nullptr;
    state.owns_tsan_fiber = false;
#else
    (void)state;
#endif
}

inline void ToolsBeforeSwitch(ToolFiberState& from, ToolFiberState* to_tools,
                              const stack::Stack* to_stack,
                              const bool from_exiting = false) noexcept {
#if TINYIO_ASAN_ENABLED
    const void* bottom = to_stack != nullptr
                             ? to_stack->low
                             : (to_tools != nullptr ? to_tools->asan_stack_bottom : nullptr);
    const std::size_t size = to_stack != nullptr
                                 ? to_stack->usable_size
                                 : (to_tools != nullptr ? to_tools->asan_stack_size : 0U);
    if (__sanitizer_start_switch_fiber != nullptr) {
        __sanitizer_start_switch_fiber(from_exiting ? nullptr : &from.asan_fake_stack, bottom,
                                       size);
    }
#else
    (void)from;
    (void)to_stack;
    (void)from_exiting;
#endif

#if TINYIO_TSAN_ENABLED
    if (to_tools != nullptr && to_tools->tsan_fiber != nullptr) {
        __tsan_switch_to_fiber(to_tools->tsan_fiber, 0);
    }
#else
    (void)to_tools;
#endif
}

inline void ToolsAfterSwitch(const ToolFiberState& current,
                             ToolFiberState* previous = nullptr) noexcept {
#if TINYIO_ASAN_ENABLED
    if (__sanitizer_finish_switch_fiber != nullptr) {
        const void* bottom_old = nullptr;
        std::size_t size_old = 0;
        __sanitizer_finish_switch_fiber(current.asan_fake_stack, &bottom_old, &size_old);
        if (previous != nullptr && previous->asan_stack_bottom == nullptr &&
            bottom_old != nullptr) {
            previous->asan_stack_bottom = bottom_old;
            previous->asan_stack_size = size_old;
        }
    }
#else
    (void)current;
    (void)previous;
#endif
}

}  // namespace tinyio::detail
