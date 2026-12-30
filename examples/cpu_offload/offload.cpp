// Show how to keep the runtime responsive even with heavy CPU work
//

#include <algorithm>
#include <chrono>
#include <print>
#include <thread>

#include "tinyio/tinyio.hpp"

using Clock = std::chrono::steady_clock;

int CountPrimes(int limit) noexcept {
    int count = 0;
    for (int n = 2; n <= limit; ++n) {
        bool prime = true;
        for (int d = 2; d * d <= n && prime; ++d) {
            prime = (n % d) != 0;
        }
        count += prime;
    }
    return count;
}

void RunDemo(bool offload) {
    tinyio::Runtime rt({.max_fibers = 16});
    tinyio::Event done(rt);
    int finished = 0;
    int total_primes = 0;
    volatile int limit = 1'500'000;  // read per call to prevent DCE/CSE in release builds
    double max_lag_ms = 0.0;
    const auto t0 = Clock::now();

    // Spawn the sibling timer first so FIFO scheduling lets it arm Sleep() before
    // inline compute fibers stall the Runtime event loop.
    TINYIO_CHECK(rt.Spawn([&] {
        while (!done.IsSet()) {
            const auto s = Clock::now();
            (void)rt.Sleep(std::chrono::milliseconds(5));
            const double ms = std::chrono::duration<double, std::milli>(Clock::now() - s).count();
            max_lag_ms = std::max(max_lag_ms, ms - 5.0);
        }
    }));

    for (int i = 0; i < 4; ++i) {
        TINYIO_CHECK(rt.Spawn([&] {
            const int n = limit;
            int primes = 0;
            if (offload) {
                tinyio::Promise<int> p(rt);
                std::jthread worker([&p, n] { p.Set(CountPrimes(n)); });
                primes = p.Wait();  // suspends fiber; sibling fibers keep running
            } else {
                primes = CountPrimes(n);  // stalls the Runtime event loop
            }
            total_primes += primes;
            if (++finished == 4) {
                done.Set();
            }
        }));
    }

    rt.Run({});
    const double wall_ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
    std::println("{:<7}: wall={:6.1f} ms   sibling_max_lag={:6.2f} ms   primes={}",
                 offload ? "offload" : "inline", wall_ms, max_lag_ms, total_primes);
}

int main() {
    RunDemo(/*offload=*/false);
    RunDemo(/*offload=*/true);
}
