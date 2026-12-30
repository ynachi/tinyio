// Cross-runtime request/reply: caller_rt queries a cache owned by owner_rt
// via Post() + Promise<Reply>. RAM hits resolve directly on owner_rt's
// scheduler loop without spawning a fiber; misses spawn a fiber for async I/O.

#include <unistd.h>

#include <chrono>
#include <print>
#include <stop_token>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>

#include "tinyio/tinyio.hpp"

struct Reply {
    std::string value;
    pid_t handled_tid = 0;
    bool spawned_fiber = false;
};

int main() {
    using Clock = std::chrono::steady_clock;

    tinyio::Runtime caller_rt({.max_fibers = 8});
    tinyio::Runtime owner_rt({.max_fibers = 8});  // declared before owner_thread
    std::unordered_map<int, std::string> cache = {{1, "hot-from-ram"}};

    std::stop_source owner_stop;
    std::jthread owner_thread([&] { owner_rt.Run(owner_stop.get_token()); });

    auto fetch = [&](int key) -> Reply {
        tinyio::Promise<Reply> reply(caller_rt);
        TINYIO_CHECK(owner_rt.Post([&, key] {
            // Fast path: RAM hit resolved on owner's scheduler loop (0 fibers spawned).
            if (auto it = cache.find(key); it != cache.end()) {
                reply.Set(Reply{
                    .value = it->second,
                    .handled_tid = ::gettid(),
                    .spawned_fiber = false,
                });
                return;
            }
            // Slow path: RAM miss -> spawn a fiber on owner_rt for async I/O.
            if (!owner_rt.Spawn([&, key] {
                    (void)owner_rt.Sleep(std::chrono::milliseconds(20));  // simulated NVMe read
                    std::string val = "loaded-from-disk-" + std::to_string(key);
                    cache.emplace(key, val);
                    reply.Set(Reply{
                        .value = std::move(val),
                        .handled_tid = ::gettid(),
                        .spawned_fiber = true,
                    });
                })) {
                reply.Set(Reply{
                    .value = "err:owner-full",
                    .handled_tid = ::gettid(),
                    .spawned_fiber = false,
                });
            }
        }));
        return reply.Wait();
    };

    TINYIO_CHECK(caller_rt.Spawn([&] {
        const pid_t caller_tid = ::gettid();
        std::println("caller_rt tid={}", caller_tid);

        auto show = [&](const char* label, int key) {
            const auto t0 = Clock::now();
            const Reply r = fetch(key);
            const double ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
            std::println("{:<18} value={:<18} owner_tid={} ({})  path={:<6}  {:5.2f} ms", label,
                         r.value, r.handled_tid,
                         r.handled_tid != caller_tid ? "cross-thread" : "same-thread",
                         r.spawned_fiber ? "fiber" : "direct", ms);
        };

        show("key 1 (RAM hit):", 1);
        show("key 2 (miss->IO):", 2);
        show("key 2 (now RAM):", 2);
        owner_stop.request_stop();  // safe: no more Post() calls will be issued
    }));

    caller_rt.Run({});
    owner_thread.join();
}
