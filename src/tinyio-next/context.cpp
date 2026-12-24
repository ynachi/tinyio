#include "tinyio-next/context.hpp"

#include <algorithm>
#include <cassert>
#include <cstdint>

#if TINYIO_ASAN_ENABLED
#    include <sanitizer/asan_interface.h>
#endif

extern "C" void ContextEntry();  // context.S; never called directly

namespace tinyio::next {

namespace {

// Where switch_stack (context.S) leaves things, in 8-byte words from sp.
#if defined(__x86_64__)
// r15  r14  r13  r12  rbx  rbp  return address
constexpr int frame_words = 7;
constexpr int entry_word = 2;   // r13
constexpr int arg_word = 3;     // r12
constexpr int return_word = 6;  // popped by ret
#elif defined(__aarch64__)
// x19  x20  x21 ... x28  x29  x30  d8 ... d15
constexpr int frame_words = 20;
constexpr int arg_word = 0;      // x19
constexpr int entry_word = 1;    // x20
constexpr int return_word = 11;  // x30
#endif

}  // namespace

Context ForgeStack(Stack stack, void (*entry)(void*), void* arg) {
    assert(reinterpret_cast<std::uintptr_t>(stack.top()) % 16 == 0);

#if TINYIO_ASAN_ENABLED
    // The previous user of this stack never returned from its last frames, so
    // ASan still considers parts of them off limits.
    __asan_unpoison_memory_region(stack.bottom, stack.size);
#endif

    auto* sp = reinterpret_cast<std::uintptr_t*>(stack.top()) - frame_words;
    std::fill_n(sp, frame_words, 0);
    sp[entry_word] = reinterpret_cast<std::uintptr_t>(entry);
    sp[arg_word] = reinterpret_cast<std::uintptr_t>(arg);
    sp[return_word] = reinterpret_cast<std::uintptr_t>(&ContextEntry);

    Context ctx;
    ctx.sp = sp;
#if TINYIO_ASAN_ENABLED
    ctx.bottom = stack.bottom;
    ctx.size = stack.size;
#endif
#if TINYIO_TSAN_ENABLED
    ctx.tsan_fiber = __tsan_create_fiber(0);
#endif
    return ctx;
}

}  // namespace tinyio::next
