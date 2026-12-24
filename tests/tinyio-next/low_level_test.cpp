// Covers steps 1 and 2 only: no Fiber, no Runtime.
#include <sys/resource.h>
#include <unistd.h>

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <stdexcept>
#include <string>

#include <gtest/gtest.h>

#include "tinyio-next/context.hpp"
#include "tinyio-next/stack_arena.hpp"

using namespace tinyio::next;

namespace {

struct PingPong {
    Context main;
    Context other;
    int count = 0;
};

void PingPongEntry(void* arg) {
    auto* p = static_cast<PingPong*>(arg);
    ContextStarted(p->other);
    for (int local = 1;; ++local) {  // `local` must survive every switch
        p->count += local;
        SwitchContext(p->other, p->main);
    }
}

// A context that throws, catches, and ends, over and over on the same stack.
// Both the unwinding and the reuse need ASan to know about the switches.
void ReuseEntry(void* arg) {
    auto* p = static_cast<PingPong*>(arg);
    ContextStarted(p->other);
    try {
        std::array<char, 64> text{};
        std::snprintf(text.data(), text.size(), "%d", p->count);
        SwitchContext(p->other, p->main);
        throw std::runtime_error(text.data());
    } catch (const std::exception& e) {
        p->count = std::stoi(e.what()) + 1;
    }
    ContextEnding(p->other);
    SwitchContext(p->other, p->main);
    std::abort();
}

// Two contexts pause inside a catch block at the same time. Each must still be
// handling its own exception when it continues.
struct Catcher {
    Context* main;
    Context ctx;
    const char* text;
    bool ok = false;
};

void CatchEntry(void* arg) {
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

[[gnu::noinline]] int Recurse(int n) {
    std::array<volatile char, 256> frame;
    frame[0] = static_cast<char>(n);
    if (n < 0) {
        return 0;  // never; keeps -Winfinite-recursion quiet
    }
    return Recurse(n + 1) + frame[0];
}

[[gnu::noinline]] void BigFrame(std::size_t n) {
    const volatile std::size_t size = n;
    auto* p = static_cast<volatile char*>(__builtin_alloca(size));
    p[0] = 1;  // lowest byte: lands in the stack below unless pages are probed
}

void RunOnOverflowStack(void (*entry)(void*)) {
    const rlimit no_core{.rlim_cur = 0, .rlim_max = 0};
    setrlimit(RLIMIT_CORE, &no_core);
    StackArena stacks(3, 64 * 1024);
    PingPong p;
    p.other = ForgeStack(stacks[2], entry, &p);
    SwitchContext(p.main, p.other);
    _exit(0);  // came back: the overflow was not caught
}

}  // namespace

TEST(LowLevelTest, PingPong) {
    StackArena stacks(1, 64 * 1024);
    PingPong p;
    p.other = ForgeStack(stacks[0], PingPongEntry, &p);
    int expected = 0;
    for (int i = 1; i <= 1000; ++i) {
        SwitchContext(p.main, p.other);
        expected += i;
        ASSERT_EQ(p.count, expected);
    }
}

TEST(LowLevelTest, Reuse) {
    StackArena stacks(1, 64 * 1024);
    PingPong p;
    for (int i = 0; i < 1000; ++i) {
        p.other = ForgeStack(stacks[0], ReuseEntry, &p);
        SwitchContext(p.main, p.other);
        SwitchContext(p.main, p.other);
        ASSERT_EQ(p.count, i + 1);
    }
}

TEST(LowLevelTest, PauseInsideCatch) {
    StackArena stacks(2, 64 * 1024);
    Context main;
    Catcher a{.main = &main, .ctx = {}, .text = "a"};
    Catcher b{.main = &main, .ctx = {}, .text = "b"};
    a.ctx = ForgeStack(stacks[0], CatchEntry, &a);
    b.ctx = ForgeStack(stacks[1], CatchEntry, &b);
    SwitchContext(main, a.ctx);
    SwitchContext(main, b.ctx);
    EXPECT_EQ(std::current_exception(), nullptr);
    SwitchContext(main, a.ctx);  // a finishes first, b still paused
    SwitchContext(main, b.ctx);
    EXPECT_TRUE(a.ok);
    EXPECT_TRUE(b.ok);
}

TEST(LowLevelDeathTest, OverflowCrashes) {
    EXPECT_DEATH(RunOnOverflowStack([](void* arg) {
                     ContextStarted(static_cast<PingPong*>(arg)->other);
                     Recurse(0);
                 }),
                 "");
    EXPECT_DEATH(RunOnOverflowStack([](void* arg) {
                     auto* p = static_cast<PingPong*>(arg);
                     ContextStarted(p->other);
                     BigFrame(140 * 1024);  // unprobed, would land in a lower stack
                     SwitchContext(p->other, p->main);
                 }),
                 "");
}
