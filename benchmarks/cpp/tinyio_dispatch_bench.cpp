// tinyio_dispatch_bench.cpp
//
// HTTP benchmark that exercises tinyio's cross-thread dispatch path.
//
// Topology:
//   Worker 0  — acceptor: runs a single accept loop; hands each accepted fd
//               to a handler via IO::Post() (the lock-free MPSC + eventfd
//               wakeup path).
//   Workers 1..N-1 — handlers: receive fds from the MPSC queue and handle
//               the full HTTP keep-alive loop on their own io_uring.
//
// When --workers=1 there are no separate handler threads; the single worker
// accepts and handles everything itself (no cross-thread dispatch).
//
// Compare against tinyio_http_bench (SO_REUSEPORT, every thread accepts) to
// isolate the cost of the dispatch mechanism.

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <future>
#include <iostream>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <vector>

#include "tinyio/logging.hpp"
#include "tinyio/net/tcp_listener.hpp"
#include "tinyio/runtime/runtime.hpp"

#include "argparse.hpp"

namespace {

std::atomic_bool g_stop_requested{false};

constexpr std::string_view kHttpResponse =
    "HTTP/1.1 200 OK\r\n"
    "Content-Type: text/plain\r\n"
    "Content-Length: 13\r\n"
    "Connection: keep-alive\r\n"
    "\r\n"
    "Hello, World!";

// ---------------------------------------------------------------------------
// CLI
// ---------------------------------------------------------------------------

struct Options {
    uint16_t port = 8080;
    size_t workers = 4;
    size_t stack_size = 64 * 1024;
};

void signal_handler(int) { g_stop_requested.store(true, std::memory_order_relaxed); }

// Fills `opts`. Returns the exit code when the program must stop right away
// (--help, or a usage error already reported on stderr).
std::optional<int> parse_args(int argc, char** argv, Options& opts) {
    argparse::ArgParser args("HTTP benchmark server: one acceptor dispatching to handler workers.");
    args.Option("port", opts.port, "port to listen on")
        .Option("workers", opts.workers, "worker threads")
        .Option("stack-size", opts.stack_size, "fiber stack size in bytes");
    if (auto exit_code = args.Parse(argc, argv)) {
        return exit_code;
    }
    if (opts.workers == 0 || opts.stack_size == 0) {
        throw std::invalid_argument("workers and stack-size must be positive");
    }
    return std::nullopt;
}

// ---------------------------------------------------------------------------
// Hot path — called inside a fiber on the handler IO
// ---------------------------------------------------------------------------

bool send_all(tinyio::IO& fio, const tinyio::UniqueFd& fd, const void* data, size_t len) noexcept {
    const auto* ptr = static_cast<const std::byte*>(data);
    while (len > 0) {
        const iovec iov{.iov_base = const_cast<std::byte*>(ptr), .iov_len = len};
        auto res = fio.Send(fd, std::span{&iov, 1});
        if (!res || *res == 0) {
            return false;
        }
        ptr += *res;
        len -= *res;
    }
    return true;
}

void handle_client(tinyio::IO& fio, int raw_fd) noexcept {
    tinyio::UniqueFd client_fd{raw_fd};
    std::byte buf[4096];
    const iovec recv_iov{.iov_base = buf, .iov_len = sizeof(buf)};

    while (!g_stop_requested.load(std::memory_order_relaxed)) {
        auto read_res = fio.Recv(client_fd, std::span{&recv_iov, 1});
        if (!read_res || *read_res == 0) {
            return;
        }

        if (!send_all(fio, client_fd, kHttpResponse.data(), kHttpResponse.size())) {
            return;
        }
    }
}

// ---------------------------------------------------------------------------
// Acceptor fiber — runs on worker 0
//
// For each accepted connection, dispatches the raw fd to a handler worker via
// IO::Post().  If handlers is empty (--workers=1) it spawns the handler fiber
// locally instead.
// ---------------------------------------------------------------------------

void accept_and_dispatch(tinyio::IO& acceptor, std::vector<tinyio::IO*> handlers,
                         uint16_t port) noexcept {
    auto listener = tinyio::TcpListener::Bind(port, "0.0.0.0", 4096);
    if (!listener) {
        std::cerr << "[acceptor] bind failed: " << listener.error().Message() << '\n';
        return;
    }

    tinyio::UniqueFd server_fd = std::move(*listener);
    size_t next = 0;

    while (!g_stop_requested.load(std::memory_order_relaxed)) {
        auto client = acceptor.Accept(server_fd);
        if (!client) {
            if (!g_stop_requested.load(std::memory_order_relaxed)) {
                std::cerr << "[acceptor] accept failed: " << client.error().Message() << '\n';
            }
            return;
        }

        const int raw_fd = client->Release();

        if (handlers.empty()) {
            // Single-worker mode: no cross-thread dispatch, handle locally.
            (void)acceptor.Spawn([raw_fd](tinyio::IO& io) noexcept { handle_client(io, raw_fd); });
        } else {
            // Cross-thread dispatch: post the fd to the next handler (round-robin).
            tinyio::IO& target = *handlers[next++ % handlers.size()];
            if (!target.Post([raw_fd](tinyio::IO& io) noexcept { handle_client(io, raw_fd); })) {
                // Post() returned false (OOM); close the fd rather than leak it.
                ::close(raw_fd);
            }
        }
    }
}

}  // namespace

// ---------------------------------------------------------------------------
// main
// ---------------------------------------------------------------------------

int main(int argc, char** argv) {
    try {
        Options opts;
        if (auto exit_code = parse_args(argc, argv, opts)) {
            return *exit_code;
        }
        std::signal(SIGINT, signal_handler);
        std::signal(SIGTERM, signal_handler);
        std::signal(SIGPIPE, SIG_IGN);

        const size_t n = opts.workers;
        std::cout << "tinyio_dispatch_bench port=" << opts.port << " workers=" << n
                  << " (1 acceptor + " << (n > 1 ? n - 1 : 0) << " handlers)"
                  << " stack_size=" << opts.stack_size << '\n';

        // Each worker thread creates its IO on its own stack (owner_tid_ is
        // recorded in the constructor), signals the pointer via a promise, then
        // enters run().  We collect the pointers before posting the accept fiber.
        std::vector<std::promise<tinyio::IO*>> io_promises(n);
        std::vector<std::future<tinyio::IO*>> io_futures;
        io_futures.reserve(n);
        for (auto& p : io_promises) {
            io_futures.push_back(p.get_future());
        }

        std::vector<std::stop_source> stop_sources(n);
        std::vector<std::jthread> threads;
        threads.reserve(n);

        for (size_t i = 0; i < n; ++i) {
            threads.emplace_back([i, opts, &promise = io_promises[i],
                                  st = stop_sources[i].get_token()] mutable noexcept {
                tinyio::IoOptions io_opts;
                io_opts.stack_size = opts.stack_size;
                tinyio::IO worker(i, io_opts);

                // Signal the IO pointer before entering run() so that the
                // main thread can Post() the accept fiber into the queue.
                promise.set_value(&worker);

                worker.Run(st);
                // worker destroyed here. For a handler that is only safe
                // because main joins worker 0, the one thread that Posts to
                // handlers, before it stops any handler.
            });
        }

        // Wait for all IO instances to be initialised.
        std::vector<tinyio::IO*> ios;
        ios.reserve(n);
        for (auto& f : io_futures) {
            ios.push_back(f.get());
        }

        // Build handler list: workers 1..N-1.
        std::vector<tinyio::IO*> handlers(ios.begin() + (n > 1 ? 1 : 0), ios.end());

        // Post the acceptor fiber to worker 0 via the cross-thread MPSC queue.
        // run() will drain it on the very first tick().
        if (!ios[0]->Post([handlers = std::move(handlers),
                           port = opts.port](tinyio::IO& io) mutable noexcept {
                accept_and_dispatch(io, std::move(handlers), port);
            })) {
            std::cerr << "failed to post accept fiber to worker 0\n";
            for (auto& src : stop_sources) {
                src.request_stop();
            }
            return 1;
        }

        while (!g_stop_requested.load(std::memory_order_relaxed)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }

        // Shut down in dependency order. Worker 0's acceptor Posts to the
        // handlers, and no Post() may start once its target's ~IO() has begun.
        // Stopping everything at once would let a handler finish Run() and be
        // destroyed while the acceptor is still dispatching to it. So stop
        // and join worker 0 first. The handlers it posted to are then free to
        // stop, and their jthreads join when `threads` goes out of scope.
        stop_sources[0].request_stop();
        threads[0].join();
        for (size_t i = 1; i < n; ++i) {
            stop_sources[i].request_stop();
        }
    } catch (const std::exception& e) {
        std::cerr << "error: " << e.what() << '\n';
        return 1;
    }
    return 0;
}
