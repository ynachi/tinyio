// Covers steps 1 and 2 only: no Fiber, no Runtime.
#include "context.hpp"
#include "stack_arena.hpp"

#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <stdexcept>
#include <string>

#define CHECK(x) \
    ((x) ? void() : (std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x), std::exit(1)))

#if TINYIO_ASAN_ENABLED
// Let overflows end in a plain SIGSEGV, which is what overflow_crashes expects.
extern "C" const char* __asan_default_options() { return "handle_segv=0"; }
#endif
#if TINYIO_TSAN_ENABLED
extern "C" const char* __tsan_default_options() { return "handle_segv=0"; }
#endif

using namespace tinyio::next;

namespace {

struct PingPong {
    Context main;
    Context other;
    int     count = 0;
};

void ping_pong_entry(void* arg) {
    auto* p = static_cast<PingPong*>(arg);
    ContextStarted(p->other);
    for (int local = 1;; ++local) {  // `local` must survive every switch
        p->count += local;
        SwitchContext(p->other, p->main);
    }
}

void ping_pong() {
    StackArena stacks(1, 64 * 1024);
    PingPong p;
    p.other = ForgeStack(stacks[0], ping_pong_entry, &p);
    int expected = 0;
    for (int i = 1; i <= 1000; ++i) {
        SwitchContext(p.main, p.other);
        expected += i;
        CHECK(p.count == expected);
    }
}

// A context that throws, catches, and ends, over and over on the same stack.
// Both the unwinding and the reuse need ASan to know about the switches.
void reuse_entry(void* arg) {
    auto* p = static_cast<PingPong*>(arg);
    ContextStarted(p->other);
    try {
        char text[64];
        std::snprintf(text, sizeof text, "%d", p->count);
        SwitchContext(p->other, p->main);
        throw std::runtime_error(text);
    } catch (const std::exception& e) {
        p->count = std::stoi(e.what()) + 1;
    }
    ContextEnding(p->other);
    SwitchContext(p->other, p->main);
    std::abort();
}

void reuse() {
    StackArena stacks(1, 64 * 1024);
    PingPong p;
    for (int i = 0; i < 1000; ++i) {
        p.other = ForgeStack(stacks[0], reuse_entry, &p);
        SwitchContext(p.main, p.other);
        SwitchContext(p.main, p.other);
        CHECK(p.count == i + 1);
    }
}

// Two contexts pause inside a catch block at the same time. Each must still be
// handling its own exception when it continues.
struct Catcher {
    Context*    main;
    Context     ctx;
    const char* text;
    bool        ok = false;
};

void catch_entry(void* arg) {
    auto* c = static_cast<Catcher*>(arg);
    ContextStarted(c->ctx);
    try {
        throw std::runtime_error(c->text);
    } catch (const std::exception& e) {
        SwitchContext(c->ctx, *c->main);
        try {
            throw;  // rethrows whatever C++ thinks is being handled
        } catch (const std::exception& current) {
            c->ok = &current == &e && std::string(e.what()) == c->text;
        }
    }
    ContextEnding(c->ctx);
    SwitchContext(c->ctx, *c->main);
    std::abort();
}

void pause_inside_catch() {
    StackArena stacks(2, 64 * 1024);
    Context main;
    Catcher a{&main, {}, "a"}, b{&main, {}, "b"};
    a.ctx = ForgeStack(stacks[0], catch_entry, &a);
    b.ctx = ForgeStack(stacks[1], catch_entry, &b);
    SwitchContext(main, a.ctx);
    SwitchContext(main, b.ctx);
    CHECK(std::current_exception() == nullptr);
    SwitchContext(main, a.ctx);  // a finishes first, b still paused
    SwitchContext(main, b.ctx);
    CHECK(a.ok && b.ok);
}

[[gnu::noinline]] int recurse(int n) {
    volatile char frame[256];
    frame[0] = static_cast<char>(n);
    if (n < 0) return 0;  // never; keeps -Winfinite-recursion quiet
    return recurse(n + 1) + frame[0];
}

[[gnu::noinline]] void big_frame(std::size_t n) {
    auto* p = static_cast<volatile char*>(__builtin_alloca(n));
    p[0] = 1;  // lowest byte: lands in the stack below unless pages are probed
}

// Runs entry on the highest of 3 stacks in a child process; returns the signal it died of.
int signal_of(void (*entry)(void*)) {
    const pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        const rlimit no_core{0, 0};
        setrlimit(RLIMIT_CORE, &no_core);
        StackArena stacks(3, 64 * 1024);
        PingPong p;
        p.other = ForgeStack(stacks[2], entry, &p);
        SwitchContext(p.main, p.other);
        _exit(0);  // came back: the overflow was not caught
    }
    int status = 0;
    CHECK(waitpid(pid, &status, 0) == pid);
    return WIFSIGNALED(status) ? WTERMSIG(status) : 0;
}

void overflow_crashes() {
    CHECK(signal_of([](void* arg) {
              ContextStarted(static_cast<PingPong*>(arg)->other);
              recurse(0);
          }) == SIGSEGV);
    CHECK(signal_of([](void* arg) {
              auto* p = static_cast<PingPong*>(arg);
              ContextStarted(p->other);
              big_frame(140 * 1024);  // unprobed, would land in a lower stack
              SwitchContext(p->other, p->main);
          }) == SIGSEGV);
}

}  // namespace

int main() {
    ping_pong();
    reuse();
    pause_inside_catch();
    overflow_crashes();
    std::puts("low-level: ok");
}
