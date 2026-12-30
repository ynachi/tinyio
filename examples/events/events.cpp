// Events broadcast N->1 and fan-in 1->N
//
//
#include <chrono>
#include <print>

#include "tinyio/event.hpp"
#include "tinyio/runtime.hpp"

int main() {
    tinyio::Runtime rt({.max_fibers = 16});

    tinyio::Event start{rt};
    tinyio::Event all_done{rt};
    int remaining{3};

    // Fan-out: 3 workers park on `start`, then run concurrently when it fires.
    const auto start_time = std::chrono::steady_clock::now();
    for (int id = 0; id < 3; ++id) {
        TINYIO_CHECK(rt.Spawn([&, id] {
            start.Wait();
            (void)rt.Sleep(std::chrono::milliseconds(100 * (id + 1)));
            const auto ms = std::chrono::duration<double, std::milli>(
                                std::chrono::steady_clock::now() - start_time)
                                .count();
            std::println("worker {} finished, duration {:.1f}ms", id, ms);
            if (--remaining == 0) {
                all_done.Set();
            }
        }));
    }

    // Coordinator: broadcasts `start`, then parks until all 3 finish.
    TINYIO_CHECK(rt.Spawn([&] {
        // Workers were spawned first, so FIFO order parks them on start.Wait() before this runs.
        std::println("releasing workers...");
        start.Set();
        all_done.Wait();
        const auto total_ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start_time)
                .count();
        // show that the run is concurrent
        std::println("all workers done in {:.1f}ms", total_ms);
    }));

    rt.Run({});
}
